// metal_runtime_surface_picture.inl: part of metal_runtime.cpp (one translation unit, included at one place).
//
// What Metal draws into an IOSurface, for a program that shows it through OpenGL (CGLTexImageIOSurface2D). On a Mac both see
// the surface's memory. Here a texture over a surface is an image of its own in the driver's tiling, which another API cannot
// read, so a surface that OpenGL asked for has a second, linear image (metal_runtime_surface_picture.hpp) whose memory the host's
// GL imports. A command buffer that draws into the surface ends with a copy into that one: by the time the program shows the
// frame the picture is on its way already, and nothing is copied for a surface OpenGL never asked for. Deus Ex: Mankind Divided
// draws its frames with Metal into three surfaces and puts them into its window with glBlitFramebuffer.
//
// Not covered: what a compute kernel writes into such a texture, and what was drawn before OpenGL asked for the surface.

namespace surface_pictures {

std::mutex g_mtx;       // the surfaces' places for their pictures; leaf
std::mutex g_make_mtx;  // one image at a time
std::atomic<uint32_t> g_asked{0};  // before the first one there is nothing to look for

// The image `p` is copied into, made as large as `like` at the first call. False: there is none.
bool have_image(SurfacePicture& p, const vk::VkAllocatedImage& like) {
    std::lock_guard lock(g_make_mtx);
    if (p.image.image != VK_NULL_HANDLE) return true;
    if (p.failed.load(std::memory_order_relaxed)) return false;
    // The colors as they are stored: a copy between an sRGB and a plain image would convert them.
    const VkFormat format = srgb_to_unorm(like.format) != like.format ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    const bool made = p.dma_buf ? g_vk->create_dmabuf_image(like.width, like.height, format, kUsage, p.image, p.memory)
                                : g_vk->create_linear_shared_image(like.width, like.height, format, kUsage, p.image, p.memory);
    if (!made) {
        p.image = {};
        p.failed.store(true, std::memory_order_relaxed);
        MLR_LOGE(kTag, "An IOSurface for OpenGL: no %ux%u image that both can use (%s); its picture stays black there", like.width,
                 like.height, p.dma_buf ? "dma-buf" : "linear");
        return false;
    }
    p.width = like.width;
    p.height = like.height;
    MLR_LOGI(kTag, "An IOSurface for OpenGL: %ux%u, VkFormat %d, copied through %s", p.width, p.height, static_cast<int>(like.format),
             p.dma_buf ? "a dma-buf" : p.memory.fd >= 0 ? "shared memory" : "memory the CPU sees");
    return true;
}

// `cb` draws or copies into `tex`. The program records one encoder of a command buffer at a time: no lock.
void note(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex) {
    if (g_asked.load(std::memory_order_relaxed) == 0) [[likely]] return;
    const MlrMTLTexture* over = tex;
    while (over && !over->iosurface) over = over->parent;
    if (!cb || !over || tex->vk_img.image == VK_NULL_HANDLE) return;
    std::shared_ptr<SurfacePicture> picture;
    {
        std::lock_guard lock(g_mtx);
        const std::shared_ptr<void>* const place = frameworks::io_surface_picture(over->iosurface, over->iosurface_plane);
        if (place) picture = std::static_pointer_cast<SurfacePicture>(*place);
    }
    const MlrMTLTexture* made_as = over;  // a view says its own format, a blit goes by the image's
    while (made_as->parent) made_as = made_as->parent;
    const vk::VkAllocatedImage& image = made_as->vk_img;
    if (!picture || image.samples != 1 || vk_format_is_depth(image.format) || !have_image(*picture, image)) return;
    if (!cb->surface_draws) cb->surface_draws = new std::vector<SurfaceDraw>;
    for (const SurfaceDraw& d : *cb->surface_draws) {
        if (d.picture == picture) return;
    }
    objc::retain_object(tex);
    cb->surface_draws->push_back({tex, std::move(picture)});
}

// Among the last commands of `cb`, behind its passes and before cb_host_barrier_locked's barrier, which makes the copy visible
// outside this device's caches.
void record_locked(MlrMTLCommandBuffer* cb) {
    if (!cb->surface_draws) [[likely]] return;
    const VkCommandBuffer cmd = cb->cmd;
    for (SurfaceDraw& d : *cb->surface_draws) {
        vk::VkAllocatedImage& from = d.tex->vk_img;
        const VkImage to = d.picture->image.image;
        const VkImageLayout home = tex_home_layout(d.tex);
        {
            ScopedBarrierBatch both(cmd);
            cmd_transition_image(cmd, from.image, VK_IMAGE_ASPECT_COLOR_BIT, from.mip_levels, from.array_layers, layout_now(from),
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            // Written as a whole: what it held need not be kept.
            cmd_transition_image(cmd, to, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        VkImageBlit whole{};  // a blit, not a copy: the surface is BGRA, the picture RGBA
        whole.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        whole.srcOffsets[1] = {static_cast<int32_t>(from.width), static_cast<int32_t>(from.height), 1};
        whole.dstSubresource = whole.srcSubresource;
        whole.dstOffsets[1] = {static_cast<int32_t>(d.picture->width), static_cast<int32_t>(d.picture->height), 1};
        vkCmdBlitImage(cmd, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole,
                       VK_FILTER_NEAREST);
        {
            ScopedBarrierBatch both(cmd);
            cmd_transition_image(cmd, from.image, VK_IMAGE_ASPECT_COLOR_BIT, from.mip_levels, from.array_layers,
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
            cmd_transition_image(cmd, to, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_GENERAL);
        }
        set_layout(from, home);
    }
    cb->raster_owner = nullptr;
}

// `cb` has its number: who wants the picture waits for that one from here on.
void numbered(const MlrMTLCommandBuffer* cb) {
    if (!cb->surface_draws) [[likely]] return;
    for (const SurfaceDraw& d : *cb->surface_draws) d.picture->newest.store(cb->submit_seq, std::memory_order_release);
}

// The GPU has finished `cb`, or it was never committed.
void drop(MlrMTLCommandBuffer* cb) {
    std::vector<SurfaceDraw>* const draws = std::exchange(cb->surface_draws, nullptr);
    if (!draws) [[likely]] return;
    for (const SurfaceDraw& d : *draws) objc::release_object(d.tex);
    delete draws;
}

}  // namespace surface_pictures

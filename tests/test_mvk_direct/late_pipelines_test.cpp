// Pipelines built in the order the picture needs them (runtime/graphics/mvk/late_pipelines.cpp).
//
// Against a made-up driver whose compiles end when the test says so: who is built first, which draws reach the driver and
// with which pipeline, and what happens to what the game destroys meanwhile. Then on this PC's GPU, with descriptor sets
// folded as on a phone: once everything is there, the picture is the one the game's own calls give.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../runtime/graphics/mvk/late_pipelines.hpp"
#include "../../runtime/graphics/mvk/pipeline_book.hpp"
#include "../../runtime/graphics/mvk/set_fold.hpp"
#include "gpu.hpp"

namespace book = machlator::gfx::mvk::book;
namespace fold = machlator::gfx::mvk::fold;
namespace late = machlator::gfx::mvk::late;
using namespace std::chrono_literals;

namespace {

std::string file(const char* name) {
    const std::string p = (std::filesystem::temp_directory_path() / (std::string("mlr_late_") + name)).string();
    std::filesystem::remove(p);
    return p;
}

// --- the made-up driver ---

struct Driver {
    std::mutex m;
    std::condition_variable cv;
    std::unordered_map<uint64_t, std::string> alive;
    uint64_t last = 0x1000;
    size_t wrong = 0;                 // used or destroyed after it was gone
    size_t views = 0, passes = 0;     // calls that reached it
    bool held = false;                // compiles that have begun stand still
    std::vector<uint32_t> begun;      // the codes of the shaders, in the order their pipelines were begun
    std::vector<uint32_t> refused;    // these fail
    std::vector<uint32_t> in_cache;
    std::vector<std::string> made;    // what each pipeline was made from
    std::map<uint64_t, std::vector<std::pair<uint64_t, uint32_t>>> drawn;  // command buffer -> (pipeline, vertices)
    std::map<uint64_t, uint64_t> bound;

    uint64_t add(std::string what) {
        std::lock_guard lock(m);
        alive[++last] = std::move(what);
        return last;
    }
    std::string use(uint64_t h) {
        std::lock_guard lock(m);
        const auto it = alive.find(h);
        if (it != alive.end()) return it->second;
        ++wrong;
        return "?";
    }
    void remove(uint64_t h) {
        if (h == 0) return;
        std::lock_guard lock(m);
        wrong += alive.erase(h) != 1;
    }
    void hold(bool on) {
        std::lock_guard lock(m);
        held = on;
        cv.notify_all();
    }
    size_t count(const char* kind) {
        std::lock_guard lock(m);
        return static_cast<size_t>(std::count_if(alive.begin(), alive.end(), [kind](const auto& a) { return a.second.starts_with(kind); }));
    }
    std::vector<uint32_t> order() {
        std::lock_guard lock(m);
        return begun;
    }
    uint32_t code_of(uint64_t pipeline) {  // of one that is bound
        const std::string t = use(pipeline);
        uint32_t code = 0;
        if (t.size() > 12) memcpy(&code, t.data() + 8, 4);
        return code;
    }
};
Driver* g_driver = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL make_shader(VkDevice, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks*, VkShaderModule* o) {
    *o = (VkShaderModule)g_driver->add("shader" + std::string(reinterpret_cast<const char*>(ci->pCode), ci->codeSize));
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL make_sampler(VkDevice, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler* o) {
    *o = (VkSampler)g_driver->add("sampler");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL make_set(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* o) {
    *o = (VkDescriptorSetLayout)g_driver->add("set");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL make_layout(VkDevice, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks*, VkPipelineLayout* o) {
    *o = (VkPipelineLayout)g_driver->add("layout" + std::to_string(ci->pushConstantRangeCount ? ci->pPushConstantRanges[0].size : 0));
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL make_pass(VkDevice, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks*, VkRenderPass* o) {
    *o = (VkRenderPass)g_driver->add("pass" + std::to_string(ci->attachmentCount));
    return VK_SUCCESS;
}
template <typename H>
VKAPI_ATTR void VKAPI_CALL unmake(VkDevice, H h, const VkAllocationCallbacks*) { g_driver->remove((uint64_t)h); }

VKAPI_ATTR VkResult VKAPI_CALL make_pipelines(VkDevice, VkPipelineCache, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                              const VkAllocationCallbacks*, VkPipeline* out) {
    VkResult all = VK_SUCCESS;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = VK_NULL_HANDLE;
        const std::string shader = g_driver->use((uint64_t)ci[i].pStages[0].module);
        uint32_t code = 0;
        memcpy(&code, shader.data() + 6 + 4, 4);
        std::string what = "pipeline" + std::string(reinterpret_cast<const char*>(&code), 4) + g_driver->use((uint64_t)ci[i].layout) +
                           g_driver->use((uint64_t)ci[i].renderPass) + ci[i].pStages[0].pName;
        const bool only_cache = ci[i].flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        {
            std::unique_lock lock(g_driver->m);
            const bool cached = std::count(g_driver->in_cache.begin(), g_driver->in_cache.end(), code) != 0;
            if (only_cache && !cached) {
                all = VK_PIPELINE_COMPILE_REQUIRED;
                continue;
            }
            if (!cached) {
                g_driver->begun.push_back(code);
                g_driver->cv.notify_all();
                g_driver->cv.wait(lock, [] { return !g_driver->held; });
            }
            if (std::count(g_driver->refused.begin(), g_driver->refused.end(), code)) {
                all = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                continue;
            }
            g_driver->made.push_back(what);
        }
        out[i] = (VkPipeline)g_driver->add(std::move(what));
    }
    return all;
}

VKAPI_ATTR VkResult VKAPI_CALL cb_begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo*) {
    std::lock_guard lock(g_driver->m);
    g_driver->drawn[(uint64_t)cb].clear();
    g_driver->bound[(uint64_t)cb] = 0;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL cb_end(VkCommandBuffer) { return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL cb_bind(VkCommandBuffer cb, VkPipelineBindPoint at, VkPipeline p) {
    (void)g_driver->use((uint64_t)p);
    std::lock_guard lock(g_driver->m);
    if (at == VK_PIPELINE_BIND_POINT_GRAPHICS) g_driver->bound[(uint64_t)cb] = (uint64_t)p;
}
VKAPI_ATTR void VKAPI_CALL cb_draw(VkCommandBuffer cb, uint32_t v, uint32_t, uint32_t, uint32_t) {
    std::lock_guard lock(g_driver->m);
    g_driver->drawn[(uint64_t)cb].push_back({g_driver->bound[(uint64_t)cb], v});
}
VKAPI_ATTR void VKAPI_CALL cb_view(VkCommandBuffer, uint32_t, uint32_t, const VkViewport*) { ++g_driver->views; }
VKAPI_ATTR void VKAPI_CALL cb_pass(VkCommandBuffer, const VkRenderPassBeginInfo*, VkSubpassContents) { ++g_driver->passes; }
VKAPI_ATTR void VKAPI_CALL cb_draw_indexed(VkCommandBuffer cb, uint32_t n, uint32_t, uint32_t, int32_t, uint32_t) { cb_draw(cb, n, 1, 0, 0); }

PFN_vkVoidFunction made_up(const char* name) {
    const std::string s = name;
#define FN(n, f) if (s == n) return reinterpret_cast<PFN_vkVoidFunction>(&f)
    FN("vkCreateShaderModule", make_shader);
    FN("vkCreateSampler", make_sampler);
    FN("vkCreateDescriptorSetLayout", make_set);
    FN("vkCreatePipelineLayout", make_layout);
    FN("vkCreateRenderPass", make_pass);
    FN("vkDestroyShaderModule", unmake<VkShaderModule>);
    FN("vkDestroySampler", unmake<VkSampler>);
    FN("vkDestroyDescriptorSetLayout", unmake<VkDescriptorSetLayout>);
    FN("vkDestroyPipelineLayout", unmake<VkPipelineLayout>);
    FN("vkDestroyRenderPass", unmake<VkRenderPass>);
    FN("vkDestroyPipeline", unmake<VkPipeline>);
    FN("vkBeginCommandBuffer", cb_begin);
    FN("vkEndCommandBuffer", cb_end);
    FN("vkCmdBindPipeline", cb_bind);
    FN("vkCmdDraw", cb_draw);
    FN("vkCmdDrawIndexed", cb_draw_indexed);
    FN("vkCmdSetViewport", cb_view);
    FN("vkCmdBeginRenderPass", cb_pass);
#undef FN
    return nullptr;
}

// What the game's calls lead to.
template <typename F>
F game(const char* name) {
    PFN_vkVoidFunction f = late::function(name);
    if (!f) f = book::function(name);
    if (!f) f = made_up(name);
    return reinterpret_cast<F>(f);
}

std::atomic<bool> g_allowed{true};
std::mutex g_thread_mtx;
std::vector<std::pair<uint32_t, int>> g_thread_said;  // under g_thread_mtx

std::string g_said;

late::Hooks hooks(uint32_t usual, uint32_t most) {
    late::Hooks h;
    h.next = &made_up;
    h.log = [](bool, const char* t) { (g_said += t) += '\n'; };
    h.create = &make_pipelines;
    h.usual = usual;
    h.most = most;
    h.allowed = [] { return g_allowed.load(); };
    h.thread = [](uint32_t i, int u) {
        std::lock_guard lock(g_thread_mtx);
        g_thread_said.push_back({i, u});
    };
    return h;
}

constexpr uint32_t kSceneAttachments = 2;

// A game with one pass that has a depth buffer, one without, and pipelines told apart by a number in their shader.
struct Game {
    Driver driver;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkRenderPass scene = VK_NULL_HANDLE, flat = VK_NULL_HANDLE;

    Game() {
        g_driver = &driver;
        g_allowed = true;
    }
    void objects() {
        VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.pushConstantRangeCount = 1;
        li.pPushConstantRanges = &range;
        ASSERT_EQ(game<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(nullptr, &li, nullptr, &layout), VK_SUCCESS);
        VkAttachmentDescription at[2]{};
        at[0].format = VK_FORMAT_R8G8B8A8_UNORM;
        at[1].format = VK_FORMAT_D32_SFLOAT;
        for (auto& a : at) a.samples = VK_SAMPLE_COUNT_1_BIT;
        const VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, depth{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &color;
        sub.pDepthStencilAttachment = &depth;
        VkRenderPassCreateInfo pi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        pi.attachmentCount = kSceneAttachments;
        pi.pAttachments = at;
        pi.subpassCount = 1;
        pi.pSubpasses = &sub;
        ASSERT_EQ(game<PFN_vkCreateRenderPass>("vkCreateRenderPass")(nullptr, &pi, nullptr, &scene), VK_SUCCESS);
        sub.pDepthStencilAttachment = nullptr;
        pi.attachmentCount = 1;
        ASSERT_EQ(game<PFN_vkCreateRenderPass>("vkCreateRenderPass")(nullptr, &pi, nullptr, &flat), VK_SUCCESS);
    }
    VkShaderModule shader(uint32_t code) {
        std::vector<uint32_t> words(64, 0);
        words[0] = 0x07230203;
        words[1] = code;
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize = words.size() * 4;
        si.pCode = words.data();
        VkShaderModule m = VK_NULL_HANDLE;
        game<PFN_vkCreateShaderModule>("vkCreateShaderModule")(nullptr, &si, nullptr, &m);
        return m;
    }
    // As mvk_direct.cpp does it.
    late::Made ask(VkShaderModule m, VkRenderPass pass, VkPipeline* out, const std::function<void(VkGraphicsPipelineCreateInfo&)>& change = {}) {
        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_VERTEX_BIT;
        st.module = m;
        st.pName = "main";
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 1;
        ci.pStages = &st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pRasterizationState = &rs;
        ci.layout = layout;
        ci.renderPass = pass;
        if (change) change(ci);
        const uint64_t frame = late::frames();
        const late::Made how = late::create(ci, out);
        if (how != late::Made::kNo) return how;
        EXPECT_GE(make_pipelines(nullptr, VK_NULL_HANDLE, 1, &ci, nullptr, out), 0);
        (void)book::made(ci);
        late::made_by_call(ci, *out, frame);
        return how;
    }
    // The shader goes at once, as Vulkan allows.
    late::Made ask(uint32_t code, VkRenderPass pass, VkPipeline* out) {
        const VkShaderModule m = shader(code);
        const late::Made how = ask(m, pass, out);
        game<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(nullptr, m, nullptr);
        return how;
    }
    void destroy(VkPipeline p) { game<PFN_vkDestroyPipeline>("vkDestroyPipeline")(nullptr, p, nullptr); }

    static VkCommandBuffer cb(uint64_t n) { return (VkCommandBuffer)(0x77000000 + n * 16); }
    static void begin(VkCommandBuffer c, bool once = true) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = once ? VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT : 0;
        game<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(c, &bi);
    }
    static void bind(VkCommandBuffer c, VkPipeline p) { game<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p); }
    static void draw(VkCommandBuffer c, uint32_t n) { game<PFN_vkCmdDraw>("vkCmdDraw")(c, n, 1, 0, 0); }
    static void end(VkCommandBuffer c) { game<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(c); }
    // The shaders of the draws that reached the driver.
    std::vector<uint32_t> reached(VkCommandBuffer c) {
        std::vector<std::pair<uint64_t, uint32_t>> d;
        {
            std::lock_guard lock(driver.m);
            d = driver.drawn[(uint64_t)c];
        }
        std::vector<uint32_t> out;
        for (const auto& [p, n] : d) out.push_back(driver.code_of(p));
        return out;
    }
    bool until(const std::function<bool()>& ok) {
        for (int i = 0; i < 5000; ++i) {
            if (ok()) return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }
    bool idle() { return until([] { return !late::busy(); }); }
    void leave() {
        game<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(nullptr, layout, nullptr);
        game<PFN_vkDestroyRenderPass>("vkDestroyRenderPass")(nullptr, scene, nullptr);
        game<PFN_vkDestroyRenderPass>("vkDestroyRenderPass")(nullptr, flat, nullptr);
    }
};

// A thread of the game that compiles beside its frames: it was once inside a call for longer than three of them.
void beside(Game& g, uint32_t code, const std::function<void()>& work) {
    std::thread t([&] {
        VkPipeline p = VK_NULL_HANDLE;
        std::atomic<bool> done{false};
        g.driver.hold(true);
        std::thread frames([&] {
            g.until([&] {
                const auto o = g.driver.order();
                return std::count(o.begin(), o.end(), code) != 0;
            });
            for (int i = 0; i < 4; ++i) late::note_frame();
            g.driver.hold(false);
            done = true;
        });
        EXPECT_EQ(g.ask(code, g.scene, &p), late::Made::kNo);
        frames.join();
        work();
        g.destroy(p);
    });
    t.join();
}

// --- a game of which nothing is known ---

TEST(Late, FoundOutWhileTheGameRuns) {
    Game g;
    ASSERT_TRUE(book::open(nullptr, file("found"), &made_up, [](bool, const char* t) { (g_said += t) += '\n'; }));
    ASSERT_TRUE(late::start(nullptr, hooks(4, 6)));
    g.objects();
    uint32_t code = 100;
    // It stands still for its pipelines: no frame during a call, and each drawn with at once.
    for (int i = 0; i < 20; ++i) {
        VkPipeline p = VK_NULL_HANDLE;
        ASSERT_EQ(g.ask(code++, g.scene, &p), late::Made::kNo);
        Game::begin(Game::cb(1));
        Game::bind(Game::cb(1), p);
        Game::draw(Game::cb(1), 3);
        Game::end(Game::cb(1));
        late::note_frame();
        g.destroy(p);
    }
    // It goes on, on a second thread, and draws with it right afterwards.
    int late_ones = 0, calls = 0;
    std::thread t([&] {
        for (; calls < 12 && late_ones == 0; ++calls) {
            const uint32_t c = code++;
            VkPipeline p = VK_NULL_HANDLE;
            g.driver.hold(true);
            std::thread frames([&] {
                for (int i = 0; i < 5; ++i) {
                    late::note_frame();
                    std::this_thread::sleep_for(2ms);
                }
                g.driver.hold(false);
            });
            late_ones += g.ask(c, g.scene, &p) == late::Made::kLate;
            frames.join();
            late::note_frame();
            Game::begin(Game::cb(1));
            Game::bind(Game::cb(1), p);
            Game::draw(Game::cb(1), 3);
            Game::end(Game::cb(1));
            ASSERT_TRUE(g.idle());
            g.destroy(p);
        }
        // Full-screen passes are built during the call all the same.
        VkPipeline p = VK_NULL_HANDLE;
        EXPECT_EQ(g.ask(code++, g.flat, &p), late::Made::kNo);
        g.destroy(p);
    });
    t.join();
    EXPECT_EQ(late_ones, 1);
    EXPECT_EQ(calls, 7);  // six times seen
    // And only on that thread.
    std::thread([&] {
        VkPipeline p = VK_NULL_HANDLE;
        EXPECT_EQ(g.ask(code++, g.scene, &p), late::Made::kNo);
        g.destroy(p);
    }).join();
    g.leave();
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

// --- a game it is known of ---

struct Known : Game {
    explicit Known(const char* name, uint32_t usual = 2, uint32_t most = 2, std::function<void(late::Hooks&)> change = {}) {
        EXPECT_TRUE(book::open(nullptr, file(name), &made_up, nullptr));
        late::Hooks h = hooks(usual, most);
        h.goes_on = true;
        if (change) change(h);
        EXPECT_TRUE(late::start(nullptr, h));
        objects();
    }
};

TEST(Late, TheScreenGoesFirst) {
    Known g("first", 1, 1);  // one thread: what it begins is what it was given
    late::summary();  // it tells what came since the last time it was asked: not what the tests before this one did
    beside(g, 999, [&] {
        g.driver.hold(true);
        std::vector<VkPipeline> p(20);
        for (uint32_t i = 0; i < p.size(); ++i) ASSERT_EQ(g.ask(i, g.scene, &p[i]), late::Made::kLate);
        ASSERT_TRUE(g.until([&] { return g.driver.order().size() == 2; }));  // it has the first
        const VkCommandBuffer c = Game::cb(2);
        auto frame = [&](const std::vector<uint32_t>& objects) {
            Game::begin(c);
            for (uint32_t o : objects) {
                Game::bind(c, p[o]);
                Game::draw(c, 3);
            }
            Game::end(c);
            late::note_frame();
        };
        EXPECT_EQ(late::stats().queued, 19u);
        for (int i = 0; i < 30; ++i) frame({15, 7});           // no longer there later on
        for (int i = 0; i < 30; ++i) frame({12, 18, 18, 18, 9});  // most of the screen is the 18th's
        EXPECT_TRUE(g.reached(c).empty());
        EXPECT_EQ(late::stats().wanted, 5u);
        const uint64_t left_out = late::stats().draws_left_out;
        EXPECT_GE(left_out, 30u * 2 + 30u * 5);
        g.driver.hold(false);
        ASSERT_TRUE(g.idle());
        std::vector<uint32_t> o = g.driver.order();
        EXPECT_EQ(o, (std::vector<uint32_t>{999, 0, 18, 12, 9, 15, 7, 1, 2, 3, 4, 5, 6, 8, 10, 11, 13, 14, 16, 17, 19}));
        // Now all of it is drawn, each with its own.
        frame({12, 18, 18, 7});
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{12, 18, 18, 7}));
        for (VkPipeline x : p) g.destroy(x);
        EXPECT_EQ(late::stats().draws_left_out, left_out);
    });
    EXPECT_NE(late::summary().find("5 were on the screen before they were ready"), std::string::npos);
    g.leave();
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

// MACHLATOR_ONLY_DRAWN: what no draw has asked for is not built, however much time there is.
TEST(Late, OnlyWhatIsDrawn) {
    Known g("only", 2, 4, [](late::Hooks& h) { h.only_drawn = true; });
    late::summary();
    const late::Stats before = late::stats();
    beside(g, 999, [&] {
        std::vector<VkPipeline> p(12);
        for (uint32_t i = 0; i < p.size(); ++i) ASSERT_EQ(g.ask(i, g.scene, &p[i]), late::Made::kLate);
        for (int i = 0; i < 20; ++i) {
            late::note_frame();
            std::this_thread::sleep_for(2ms);
        }
        EXPECT_EQ(g.driver.order(), (std::vector<uint32_t>{999}));
        EXPECT_EQ(late::stats().aside, 12u);
        EXPECT_EQ(late::stats().queued, 0u);
        EXPECT_FALSE(late::busy());
        // Nor while the game loads: nothing presented for longer than kNoPicture.
        std::this_thread::sleep_for(1600ms);
        VkPipeline more;
        ASSERT_EQ(g.ask(12, g.scene, &more), late::Made::kLate);
        std::this_thread::sleep_for(30ms);
        EXPECT_EQ(g.driver.order(), (std::vector<uint32_t>{999}));
        // A draw asks for two: these are built, left out until then.
        const VkCommandBuffer c = Game::cb(12);
        auto frame = [&](bool once, const std::vector<uint32_t>& objects) {
            Game::begin(c, once);
            for (uint32_t o : objects) {
                Game::bind(c, p[o]);
                Game::draw(c, 3);
            }
            Game::end(c);
            late::note_frame();
        };
        {
            std::lock_guard lock(g_thread_mtx);
            g_thread_said.clear();
        }
        frame(true, {7, 3});
        EXPECT_TRUE(g.until([&] { return g.driver.order().size() == 3; }));
        ASSERT_TRUE(g.idle());
        frame(true, {7, 3});
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{7, 3}));
        {
            std::lock_guard lock(g_thread_mtx);  // the threads are told that a draw was left out for them
            for (const auto& [thread, urgency] : g_thread_said) EXPECT_EQ(urgency, 1);
        }
        // One that cannot be left out waits for its own, and for no other.
        frame(false, {5});
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{5}));
        std::this_thread::sleep_for(30ms);
        std::vector<uint32_t> o = g.driver.order();
        std::sort(o.begin(), o.end());
        EXPECT_EQ(o, (std::vector<uint32_t>{3, 5, 7, 999}));
        EXPECT_EQ(late::stats().aside, 10u);
        EXPECT_EQ(late::stats().drawn - before.drawn, 3u);
        EXPECT_NE(late::summary().find("10 wait for their first draw"), std::string::npos);
        for (VkPipeline x : p) g.destroy(x);
        g.destroy(more);
        EXPECT_EQ(late::stats().aside, 0u);
    });
    g.leave();
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

// What a thread is told of its work: 0 nothing has drawn with it yet, 1 a draw was left out for it, 2 a thread waits for it.
TEST(Late, HowUrgentAThreadsWorkIs) {
    Known g("urgent", 1, 1);
    beside(g, 999, [&] {
        ASSERT_TRUE(g.idle());
        {
            std::lock_guard lock(g_thread_mtx);
            g_thread_said.clear();
        }
        g.driver.hold(true);
        VkPipeline a, b;
        ASSERT_EQ(g.ask(1, g.scene, &a), late::Made::kLate);
        ASSERT_EQ(g.ask(2, g.scene, &b), late::Made::kLate);
        ASSERT_TRUE(g.until([&] { return g.driver.order().size() == 2; }));
        const VkCommandBuffer c = Game::cb(13);
        Game::begin(c);
        Game::bind(c, b);
        Game::draw(c, 3);
        Game::end(c);
        g.driver.hold(false);
        ASSERT_TRUE(g.idle());
        {
            std::lock_guard lock(g_thread_mtx);
            ASSERT_FALSE(g_thread_said.empty());
            EXPECT_EQ(g_thread_said.back().second, 1);
            for (const auto& [thread, urgency] : g_thread_said) EXPECT_LE(urgency, 1);
        }
        g.destroy(a);
        g.destroy(b);
    });
    g.leave();
}

TEST(Late, ADrawIsThereAsSoonAsItsPipelineIs) {
    Known g("soon");
    beside(g, 999, [&] {
        g.driver.hold(true);
        VkPipeline a, b, flat;
        ASSERT_EQ(g.ask(1, g.scene, &a), late::Made::kLate);
        ASSERT_EQ(g.ask(2, g.scene, &b), late::Made::kLate);
        const VkCommandBuffer c = Game::cb(3);
        Game::begin(c);
        Game::bind(c, a);
        Game::draw(c, 3);
        g.driver.hold(false);
        ASSERT_TRUE(g.idle());
        ASSERT_EQ(g.ask(3, g.flat, &flat), late::Made::kNo);
        Game::draw(c, 4);  // in the same recording
        Game::bind(c, flat);
        Game::draw(c, 5);
        Game::bind(c, b);
        game<PFN_vkCmdDrawIndexed>("vkCmdDrawIndexed")(c, 6, 1, 0, 0, 0);
        Game::end(c);
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{1, 3, 2}));
        // Recorded for more than one submit: the draw waits.
        VkPipeline d;
        ASSERT_EQ(g.ask(4, g.scene, &d), late::Made::kLate);
        Game::begin(c, /*once=*/false);
        Game::bind(c, d);
        Game::draw(c, 3);
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{4}));
        // The launcher's switch is off: pipelines as the game asks, draws wait for those that are still on the way.
        g.driver.hold(true);
        VkPipeline e, f;
        ASSERT_EQ(g.ask(5, g.scene, &e), late::Made::kLate);
        g_allowed = false;
        std::thread later([&] {
            std::this_thread::sleep_for(20ms);
            g.driver.hold(false);
        });
        Game::begin(c);
        Game::bind(c, e);
        Game::draw(c, 3);
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{5}));
        later.join();
        EXPECT_EQ(g.ask(6, g.scene, &f), late::Made::kNo);
        g_allowed = true;
        for (VkPipeline p : {a, b, flat, d, e, f}) g.destroy(p);
    });
    g.leave();
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

TEST(Late, WhatTheGameDestroysMeanwhile) {
    Known g("gone");
    beside(g, 999, [&] {
        g.driver.hold(true);
        std::vector<VkPipeline> p(8);
        std::vector<VkShaderModule> kept;
        for (uint32_t i = 0; i < p.size(); ++i) {
            if (i % 2) {  // some keep their shader until the end
                kept.push_back(g.shader(i));
                ASSERT_EQ(g.ask(kept.back(), g.scene, &p[i]), late::Made::kLate);
            } else {
                ASSERT_EQ(g.ask(i, g.scene, &p[i]), late::Made::kLate);
            }
        }
        // 999 was the first: two more are in work.
        ASSERT_TRUE(g.until([&] { return g.driver.order().size() == 3; }));
        g.destroy(p[0]);  // in work
        g.destroy(p[5]);  // not begun
        g.leave();        // the layout and the passes
        EXPECT_EQ(g.driver.count("layout"), 1u);  // still needed
        EXPECT_EQ(g.driver.count("pass"), 1u);
        for (VkShaderModule m : kept) game<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(nullptr, m, nullptr);
        EXPECT_LE(g.driver.count("shader"), 2u);  // only of those in work
        g.driver.hold(false);
        ASSERT_TRUE(g.idle());
        EXPECT_EQ(g.driver.count("shader") + g.driver.count("layout") + g.driver.count("pass"), 0u);
        const VkCommandBuffer c = Game::cb(4);
        Game::begin(c);
        for (uint32_t i : {1u, 2u, 3u, 4u, 6u, 7u}) {
            Game::bind(c, p[i]);
            Game::draw(c, 3);
        }
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{1, 2, 3, 4, 6, 7}));
        for (uint32_t i : {1u, 2u, 3u, 4u, 6u, 7u}) g.destroy(p[i]);
        std::lock_guard lock(g.driver.m);
        for (const std::string& m : g.driver.made) EXPECT_NE(m.find("layout16pass2main"), std::string::npos);
    });
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

TEST(Late, TheDriversCacheAndItsRefusals) {
    Known g("cache", 2, 2, [](late::Hooks& h) { h.cache_only = true; });
    g.driver.in_cache = {1};
    g.driver.refused = {2};
    beside(g, 999, [&] {
        VkPipeline a, b;
        EXPECT_EQ(g.ask(1, g.scene, &a), late::Made::kCached);
        const uint64_t failed = late::stats().failed;
        EXPECT_EQ(g.ask(2, g.scene, &b), late::Made::kLate);
        ASSERT_TRUE(g.idle());
        EXPECT_EQ(late::stats().failed, failed + 1);
        const VkCommandBuffer c = Game::cb(5);
        Game::begin(c);
        Game::bind(c, a);
        Game::draw(c, 3);
        Game::bind(c, b);  // never there
        Game::draw(c, 3);
        Game::bind(c, a);
        Game::draw(c, 3);
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{1, 1}));
        g.destroy(a);
        g.destroy(b);
        // What cannot wait.
        const VkShaderModule m = g.shader(3);
        VkPipeline p;
        auto no = [&](const std::function<void(VkGraphicsPipelineCreateInfo&)>& change) {
            EXPECT_EQ(g.ask(m, g.scene, &p, change), late::Made::kNo);
            g.destroy(p);
        };
        no([](VkGraphicsPipelineCreateInfo& ci) { ci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR; });
        static VkPipelineRasterizationStateCreateInfo off{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        off.rasterizerDiscardEnable = VK_TRUE;
        no([](VkGraphicsPipelineCreateInfo& ci) { ci.pRasterizationState = &off; });
        static const VkDynamicState dynamic = VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
        static VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 1;
        dy.pDynamicStates = &dynamic;
        no([](VkGraphicsPipelineCreateInfo& ci) { ci.pDynamicState = &dy; });
        static VkPipelineCreationFeedback fb{};
        static VkPipelineCreationFeedbackCreateInfo feedback{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, nullptr, &fb, 0, nullptr};
        no([](VkGraphicsPipelineCreateInfo& ci) { ci.pNext = &feedback; });
        // Leaning on another one only saves time.
        EXPECT_EQ(g.ask(m, g.scene, &p, [](VkGraphicsPipelineCreateInfo& ci) {
            ci.flags = VK_PIPELINE_CREATE_DERIVATIVE_BIT;
            ci.basePipelineHandle = (VkPipeline)(uint64_t{0x4D4C5250} << 32 | 1);
        }), late::Made::kLate);
        ASSERT_TRUE(g.idle());
        g.destroy(p);
        game<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(nullptr, m, nullptr);
    });
    g.leave();
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

// When a pipeline was needed, not when it was asked for: a later start on another driver builds by that.
TEST(Late, TheBookKnowsWhatWasDrawn) {
    const std::string path = file("drawn");
    {
        Game g;
        ASSERT_TRUE(book::open(nullptr, path, &made_up, nullptr));
        late::Hooks h = hooks(2, 2);
        h.goes_on = true;
        ASSERT_TRUE(late::start(nullptr, h));
        g.objects();
        beside(g, 999, [&] {
            VkPipeline p[4];
            for (uint32_t i = 0; i < 4; ++i) ASSERT_EQ(g.ask(i, g.scene, &p[i]), late::Made::kLate);
            ASSERT_TRUE(g.idle());
            const VkCommandBuffer c = Game::cb(6);
            std::this_thread::sleep_for(1100ms);
            Game::begin(c);
            Game::bind(c, p[2]);
            Game::draw(c, 3);
            Game::end(c);
            VkPipeline again;  // asked for a second time: nothing new
            ASSERT_EQ(g.ask(3, g.scene, &again), late::Made::kLate);
            for (VkPipeline x : p) g.destroy(x);
            g.destroy(again);
        });
        g.leave();
    }
    for (int run = 0; run < 2; ++run) {  // now, and read back
        const auto known = book::pipelines();
        ASSERT_EQ(known.size(), 5u);
        EXPECT_EQ(known[0].second, 0u);  // built during the call
        EXPECT_EQ(known[1].second, book::Known::kNever);
        EXPECT_EQ(known[2].second, book::Known::kNever);
        EXPECT_GE(known[3].second, 1u);
        EXPECT_LE(known[3].second, 3u);
        EXPECT_EQ(known[4].second, book::Known::kNever);
        ASSERT_TRUE(book::open(nullptr, path, &made_up, nullptr));
    }
}

// Games draw the scene smaller than their frame and enlarge it themselves.
TEST(Late, TheSizeOfTheScene) {
    Known g("size");
    const VkCommandBuffer c = Game::cb(8);
    auto pass = [&](VkRenderPass p, uint32_t w, uint32_t h) {
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = p;
        bi.renderArea.extent = {w, h};
        game<PFN_vkCmdBeginRenderPass>("vkCmdBeginRenderPass")(c, &bi, VK_SUBPASS_CONTENTS_INLINE);
    };
    auto view = [&](float w, float h) {
        const VkViewport v{0, h < 0 ? -h : 0, w, h, 0, 1};
        game<PFN_vkCmdSetViewport>("vkCmdSetViewport")(c, 0, 1, &v);
    };
    auto draws = [&](uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) Game::draw(c, 3);
    };
    auto frames = [&](uint32_t w, uint32_t h, bool scene) {
        for (int i = 0; i < 16; ++i) {
            Game::begin(c);
            pass(g.scene, 2048, 2048);  // shadows: the most draws of all
            view(2048, 2048);
            draws(scene ? 90 : 0);
            if (scene) {
                pass(g.scene, 1576, 720);  // a part of the target
                view(static_cast<float>(w), -static_cast<float>(h));
                draws(30);
                view(static_cast<float>(w) / 2, static_cast<float>(h) / 2);
                draws(5);
                view(static_cast<float>(w), static_cast<float>(h));
                draws(10);
            }
            pass(g.flat, 1576, 720);  // the interface
            view(1576, 720);
            draws(70);
            Game::end(c);
            late::note_frame(1576, 720);
        }
    };
    while (late::frames() % 8 != 0) late::note_frame(1576, 720);  // eight frames are looked at together
    (void)late::scene_summary();
    frames(1056, 480, true);
    EXPECT_EQ(late::scene().width, 1056u);
    EXPECT_EQ(late::scene().height, 480u);
    frames(1576, 720, true);
    EXPECT_EQ(late::scene().width, 1576u);
    EXPECT_EQ(late::scene_summary(), "the game draws its scene at 1056x480 to 1576x720, its frame is 1576x720");
    frames(1576, 720, false);  // a menu
    EXPECT_EQ(late::scene().width, 0u);
    EXPECT_EQ(late::scene_summary(), "");
    EXPECT_EQ(g.driver.passes, 2u * 16 * 3 + 16 * 2);
    EXPECT_EQ(g.driver.views, 2u * 16 * 5 + 16 * 2);
    g.leave();
}

// A pass that is drawn once and kept.
TEST(Late, APassThatIsNotDrawnAgain) {
    Known g("again");
    beside(g, 999, [&] {
        const VkCommandBuffer c = Game::cb(9);
        VkPipeline p;
        g.driver.hold(true);
        ASSERT_EQ(g.ask(1, g.scene, &p), late::Made::kLate);
        auto pass = [&](uint64_t framebuffer) {
            Game::begin(c);
            VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            bi.renderPass = g.scene;
            bi.framebuffer = (VkFramebuffer)framebuffer;
            bi.renderArea.extent = {64, 64};
            game<PFN_vkCmdBeginRenderPass>("vkCmdBeginRenderPass")(c, &bi, VK_SUBPASS_CONTENTS_INLINE);
            Game::bind(c, p);
            Game::draw(c, 3);
            Game::draw(c, 3);
            Game::end(c);
            late::note_frame(1576, 720);
        };
        const uint64_t before = late::stats().not_again;
        pass(0x111);  // once
        for (int i = 0; i < 5; ++i) pass(0x222);
        g.driver.hold(false);
        ASSERT_TRUE(g.idle());
        for (int i = 0; i < 320; ++i) pass(0x222);  // whole since then
        EXPECT_EQ(late::stats().not_again, before + 1);
        g.destroy(p);
    });
    g.leave();
}

// Threads that ask, record and destroy at once.
TEST(Late, ManyThreads) {
    Known g("many", 4, 6);
    std::atomic<bool> stop{false};
    std::thread frames([&] {
        while (!stop) {
            late::note_frame();
            std::this_thread::sleep_for(200us);
        }
    });
    std::vector<std::thread> threads;
    std::atomic<uint32_t> late_ones{0}, wrong{0}, reached{0};
    for (uint32_t t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            uint32_t seed = t * 7919 + 1;
            auto random = [&seed](uint32_t n) { return (seed = seed * 1664525u + 1013904223u) >> 12 & 0xFFFF ? (seed >> 12) % n : 0; };
            std::vector<std::pair<uint32_t, VkPipeline>> have;
            const VkCommandBuffer c = Game::cb(100 + t);
            // One slow call first (beside its frames).
            for (uint32_t i = 0; i < 1500; ++i) {
                const uint32_t code = t * 100000 + i;
                if (i == 0) {
                    const VkShaderModule m = g.shader(code);
                    VkPipeline p = VK_NULL_HANDLE;
                    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
                    (void)g.ask(m, g.scene, &p, [&rs](VkGraphicsPipelineCreateInfo& ci) {
                        ci.pRasterizationState = &rs;
                        std::this_thread::sleep_for(1ms);
                    });
                    late::made_by_call(VkGraphicsPipelineCreateInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}, p, 0);
                    game<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(nullptr, m, nullptr);
                    g.destroy(p);
                    continue;
                }
                VkPipeline p = VK_NULL_HANDLE;
                late_ones += g.ask(code, g.scene, &p) == late::Made::kLate;
                have.push_back({code, p});
                Game::begin(c, random(20) != 0);
                std::vector<uint32_t> expected;
                for (uint32_t k = 0; k < 6; ++k) {
                    const auto& [number, pipe] = have[random(static_cast<uint32_t>(have.size()))];
                    Game::bind(c, pipe);
                    Game::draw(c, 3);
                    expected.push_back(number);
                }
                Game::end(c);
                // What reached the driver is part of it, in order.
                const std::vector<uint32_t> got = g.reached(c);
                size_t at = 0;
                for (uint32_t n : got) {
                    while (at < expected.size() && expected[at] != n) ++at;
                    wrong += at++ >= expected.size();
                }
                reached += static_cast<uint32_t>(got.size());
                while (have.size() > 12) {
                    const size_t x = random(static_cast<uint32_t>(have.size()));
                    g.destroy(have[x].second);
                    have.erase(have.begin() + static_cast<std::ptrdiff_t>(x));
                }
            }
            for (const auto& [number, pipe] : have) g.destroy(pipe);
        });
    }
    for (auto& t : threads) t.join();
    stop = true;
    frames.join();
    ASSERT_TRUE(g.idle());
    g.leave();
    EXPECT_EQ(wrong, 0u);
    EXPECT_GT(late_ones, 5000u);
    EXPECT_GT(reached, 1000u);
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
    std::lock_guard lock(g_thread_mtx);
    for (const auto& [i, u] : g_thread_said) EXPECT_TRUE(i < 6 && u >= 0 && u <= 2);
}

// --- on the GPU ---

constexpr uint32_t kSide = 128, kObjects = 40;

struct Scene {
    VkImage color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
    VkImageView views[2]{};
    VkDeviceMemory memory[3]{};
    VkBuffer back = VK_NULL_HANDLE;
    const uint32_t* pixels = nullptr;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;

    static uint32_t type(uint32_t bits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties mp;
        inst<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(g_gpu, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
        }
        return 0;
    }
    VkDeviceMemory allocate(const VkMemoryRequirements& r, VkMemoryPropertyFlags want) {
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = r.size;
        ai.memoryTypeIndex = type(r.memoryTypeBits, want);
        VkDeviceMemory m = VK_NULL_HANDLE;
        EXPECT_EQ(drv<PFN_vkAllocateMemory>("vkAllocateMemory")(g_dev, &ai, nullptr, &m), VK_SUCCESS);
        return m;
    }
    VkImage image(VkFormat f, VkImageUsageFlags usage, VkImageAspectFlags aspect, int i) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = f;
        ci.extent = {kSide, kSide, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = usage;
        VkImage im = VK_NULL_HANDLE;
        EXPECT_EQ(drv<PFN_vkCreateImage>("vkCreateImage")(g_dev, &ci, nullptr, &im), VK_SUCCESS);
        VkMemoryRequirements r;
        drv<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(g_dev, im, &r);
        memory[i] = allocate(r, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        drv<PFN_vkBindImageMemory>("vkBindImageMemory")(g_dev, im, memory[i], 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f;
        vi.subresourceRange = {aspect, 0, 1, 0, 1};
        EXPECT_EQ(drv<PFN_vkCreateImageView>("vkCreateImageView")(g_dev, &vi, nullptr, &views[i]), VK_SUCCESS);
        return im;
    }
};

template <typename F>
F played(const char* name) {  // what a game's call leads to on the phone
    PFN_vkVoidFunction f = late::function(name);
    if (!f) f = book::function(name);
    if (!f) f = fold::function(name);
    if (!f) f = g_gdpa(g_dev, name);
    return reinterpret_cast<F>(f);
}

TEST(Gpu, TheSamePictureOnceAllIsThere) {
    if (!device()) GTEST_SKIP() << "no Vulkan GPU";
    ASSERT_TRUE(fold::start(g_dev, 4, [](const char* n) { return g_gdpa(g_dev, n); }, nullptr));
    auto next = [](const char* n) -> PFN_vkVoidFunction {
        if (PFN_vkVoidFunction f = fold::function(n)) return f;
        return g_gdpa(g_dev, n);
    };
    ASSERT_TRUE(book::open(g_dev, file("gpu"), next, nullptr));
    late::Hooks h;
    h.next = next;
    h.create = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(fold::function("vkCreateGraphicsPipelines"));
    h.usual = 3;
    h.most = 5;
    h.goes_on = true;
    ASSERT_TRUE(late::start(g_dev, h));

    Scene s;
    s.color = s.image(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    s.depth = s.image(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, 1);
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = kSide * kSide * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    ASSERT_EQ(drv<PFN_vkCreateBuffer>("vkCreateBuffer")(g_dev, &bi, nullptr, &s.back), VK_SUCCESS);
    VkMemoryRequirements r;
    drv<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(g_dev, s.back, &r);
    s.memory[2] = s.allocate(r, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    drv<PFN_vkBindBufferMemory>("vkBindBufferMemory")(g_dev, s.back, s.memory[2], 0);
    void* at = nullptr;
    drv<PFN_vkMapMemory>("vkMapMemory")(g_dev, s.memory[2], 0, VK_WHOLE_SIZE, 0, &at);
    s.pixels = static_cast<const uint32_t*>(at);

    VkAttachmentDescription ad[2]{};
    ad[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    ad[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ad[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ad[1].format = VK_FORMAT_D32_SFLOAT;
    ad[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    ad[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    for (auto& a : ad) {
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    }
    const VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, depth{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &color;
    sub.pDepthStencilAttachment = &depth;
    VkRenderPassCreateInfo pi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    pi.attachmentCount = 2;
    pi.pAttachments = ad;
    pi.subpassCount = 1;
    pi.pSubpasses = &sub;
    ASSERT_EQ(played<PFN_vkCreateRenderPass>("vkCreateRenderPass")(g_dev, &pi, nullptr, &s.pass), VK_SUCCESS);
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = s.pass;
    fi.attachmentCount = 2;
    fi.pAttachments = s.views;
    fi.width = fi.height = kSide;
    fi.layers = 1;
    ASSERT_EQ(drv<PFN_vkCreateFramebuffer>("vkCreateFramebuffer")(g_dev, &fi, nullptr, &s.fb), VK_SUCCESS);
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    ASSERT_EQ(played<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(g_dev, &li, nullptr, &s.layout), VK_SUCCESS);
    VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    ci.queueFamilyIndex = g_family;
    ASSERT_EQ(drv<PFN_vkCreateCommandPool>("vkCreateCommandPool")(g_dev, &ci, nullptr, &s.pool), VK_SUCCESS);
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = s.pool;
    ai.commandBufferCount = 1;
    ASSERT_EQ(played<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(g_dev, &ai, &s.cb), VK_SUCCESS);

    // Object i: its own place, size, depth and colour, by a specialization constant.
    auto pipeline = [&](uint32_t i, bool by_game) {
        VkShaderModule m[2]{};
        for (int k = 0; k < 2; ++k) {
            const std::vector<uint32_t> code = spirv(k ? "late_frag" : "late_vert");
            VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            si.codeSize = code.size() * 4;
            si.pCode = code.data();
            EXPECT_EQ(played<PFN_vkCreateShaderModule>("vkCreateShaderModule")(g_dev, &si, nullptr, &m[k]), VK_SUCCESS);
        }
        const VkSpecializationMapEntry entry{0, 0, 4};
        const VkSpecializationInfo number{1, &entry, 4, &i};
        VkPipelineShaderStageCreateInfo st[2]{};
        for (int k = 0; k < 2; ++k) {
            st[k].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            st[k].stage = k ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            st[k].module = m[k];
            st[k].pName = "main";
            st[k].pSpecializationInfo = &number;
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        const VkDynamicState dynamics[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dynamics;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_LESS;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = 2;
        gi.pStages = st;
        gi.pVertexInputState = &vi;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pDynamicState = &dy;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pDepthStencilState = &ds;
        gi.pColorBlendState = &cb;
        gi.layout = s.layout;
        gi.renderPass = s.pass;
        VkPipeline p = VK_NULL_HANDLE;
        const late::Made how = by_game ? late::create(gi, &p) : late::Made::kNo;
        EXPECT_EQ(how == late::Made::kLate, by_game);
        if (how == late::Made::kNo) EXPECT_EQ(h.create(g_dev, VK_NULL_HANDLE, 1, &gi, nullptr, &p), VK_SUCCESS);
        for (VkShaderModule x : m) played<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(g_dev, x, nullptr);
        return p;
    };
    auto picture = [&](const std::vector<VkPipeline>& p) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        played<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(s.cb, &begin);
        VkClearValue clear[2]{};
        clear[1].depthStencil.depth = 1;
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = s.pass;
        rb.framebuffer = s.fb;
        rb.renderArea.extent = {kSide, kSide};
        rb.clearValueCount = 2;
        rb.pClearValues = clear;
        drv<PFN_vkCmdBeginRenderPass>("vkCmdBeginRenderPass")(s.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport v{0, 0, kSide, kSide, 0, 1};
        const VkRect2D sc{{0, 0}, {kSide, kSide}};
        drv<PFN_vkCmdSetViewport>("vkCmdSetViewport")(s.cb, 0, 1, &v);
        drv<PFN_vkCmdSetScissor>("vkCmdSetScissor")(s.cb, 0, 1, &sc);
        for (VkPipeline x : p) {
            played<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(s.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, x);
            played<PFN_vkCmdDraw>("vkCmdDraw")(s.cb, 6, 1, 0, 0);
        }
        drv<PFN_vkCmdEndRenderPass>("vkCmdEndRenderPass")(s.cb);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {kSide, kSide, 1};
        drv<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(s.cb, s.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.back, 1, &copy);
        played<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(s.cb);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &s.cb;
        EXPECT_EQ(drv<PFN_vkQueueSubmit>("vkQueueSubmit")(g_queue, 1, &submit, VK_NULL_HANDLE), VK_SUCCESS);
        EXPECT_EQ(drv<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(g_queue), VK_SUCCESS);
        late::note_frame();
        return std::vector<uint32_t>(s.pixels, s.pixels + kSide * kSide);
    };

    std::vector<VkPipeline> direct;
    for (uint32_t i = 0; i < kObjects; ++i) direct.push_back(pipeline(i, false));
    const std::vector<uint32_t> whole = picture(direct);
    EXPECT_GT(std::count_if(whole.begin(), whole.end(), [](uint32_t p) { return p != 0; }), kSide * kSide / 4);
    std::thread([&] {
        // Beside its frames: any call that three of them passed in.
        late::made_by_call(VkGraphicsPipelineCreateInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}, direct[0], late::frames() - 3);
        std::vector<VkPipeline> mine;
        for (uint32_t i = 0; i < kObjects; ++i) mine.push_back(pipeline(i, true));
        size_t different = 0;
        for (int i = 0; i < 2000 && late::busy(); ++i) {
            const std::vector<uint32_t> now = picture(mine);
            different += now != whole;
        }
        EXPECT_FALSE(late::busy());
        EXPECT_EQ(picture(mine), whole);
        std::printf("%zu pictures with something missing on the way\n", different);
        for (VkPipeline p : mine) played<PFN_vkDestroyPipeline>("vkDestroyPipeline")(g_dev, p, nullptr);
    }).join();
    for (VkPipeline p : direct) played<PFN_vkDestroyPipeline>("vkDestroyPipeline")(g_dev, p, nullptr);
}

// Last: the process ends.
TEST(LateZ, Stops) {
    Known g("stops", 2, 2);
    beside(g, 999, [&] {
        g.driver.hold(true);
        std::vector<VkPipeline> p(10);
        for (uint32_t i = 0; i < p.size(); ++i) ASSERT_EQ(g.ask(i, g.scene, &p[i]), late::Made::kLate);
        ASSERT_TRUE(g.until([&] { return g.driver.order().size() == 3; }));
        std::thread later([&] {
            std::this_thread::sleep_for(20ms);
            g.driver.hold(false);
        });
        late::stop(5s);
        later.join();
        EXPECT_FALSE(late::busy());
        const VkCommandBuffer c = Game::cb(7);
        Game::begin(c);
        for (VkPipeline x : p) {
            Game::bind(c, x);
            Game::draw(c, 3);
        }
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{0, 1}));
        VkPipeline after;  // still asked for: built in the call
        EXPECT_EQ(g.ask(50, g.scene, &after), late::Made::kLate);
        Game::bind(c, after);
        Game::draw(c, 3);
        EXPECT_EQ(g.reached(c), (std::vector<uint32_t>{0, 1, 50}));
        for (VkPipeline x : p) g.destroy(x);
        g.destroy(after);
    });
    g.leave();
    EXPECT_EQ(g.driver.alive.size(), 0u);
    EXPECT_EQ(g.driver.wrong, 0u);
}

}  // namespace

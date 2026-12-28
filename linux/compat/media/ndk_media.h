// The part of the NDK's media API (<media/NdkMedia*.h>, <media/NdkImage*.h>; Apache-2.0, Android Open Source Project)
// the runtime uses, with the NDK's values. The Linux build implements it in linux/host/android_media.cpp, where decoding is
// unsupported: movies end at once.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AMEDIA_OK = 0,
    AMEDIA_ERROR_BASE = -10000,
    AMEDIA_ERROR_UNKNOWN = AMEDIA_ERROR_BASE,
    AMEDIA_ERROR_UNSUPPORTED = AMEDIA_ERROR_BASE - 2,
    AMEDIA_ERROR_INVALID_OBJECT = AMEDIA_ERROR_BASE - 3,
    AMEDIA_IMGREADER_ERROR_BASE = -30000,
    AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE = AMEDIA_IMGREADER_ERROR_BASE - 1,
} media_status_t;

typedef struct ANativeWindow ANativeWindow;
typedef struct AMediaCrypto AMediaCrypto;

// AMediaFormat
typedef struct AMediaFormat AMediaFormat;
AMediaFormat* AMediaFormat_new(void);
media_status_t AMediaFormat_delete(AMediaFormat*);
const char* AMediaFormat_toString(AMediaFormat*);
bool AMediaFormat_getInt32(AMediaFormat*, const char* name, int32_t* out);
bool AMediaFormat_getInt64(AMediaFormat*, const char* name, int64_t* out);
bool AMediaFormat_getFloat(AMediaFormat*, const char* name, float* out);
bool AMediaFormat_getString(AMediaFormat*, const char* name, const char** out);
void AMediaFormat_setInt32(AMediaFormat*, const char* name, int32_t value);
extern const char* AMEDIAFORMAT_KEY_BIT_RATE;
extern const char* AMEDIAFORMAT_KEY_CHANNEL_COUNT;
extern const char* AMEDIAFORMAT_KEY_COLOR_FORMAT;
extern const char* AMEDIAFORMAT_KEY_COLOR_RANGE;
extern const char* AMEDIAFORMAT_KEY_COLOR_STANDARD;
extern const char* AMEDIAFORMAT_KEY_DISPLAY_HEIGHT;
extern const char* AMEDIAFORMAT_KEY_DISPLAY_WIDTH;
extern const char* AMEDIAFORMAT_KEY_DURATION;
extern const char* AMEDIAFORMAT_KEY_FRAME_RATE;
extern const char* AMEDIAFORMAT_KEY_HEIGHT;
extern const char* AMEDIAFORMAT_KEY_LANGUAGE;
extern const char* AMEDIAFORMAT_KEY_MIME;
extern const char* AMEDIAFORMAT_KEY_PCM_ENCODING;
extern const char* AMEDIAFORMAT_KEY_SAMPLE_RATE;
extern const char* AMEDIAFORMAT_KEY_SLICE_HEIGHT;
extern const char* AMEDIAFORMAT_KEY_STRIDE;
extern const char* AMEDIAFORMAT_KEY_WIDTH;

// AMediaDataSource
typedef struct AMediaDataSource AMediaDataSource;
typedef ssize_t (*AMediaDataSourceReadAt)(void* userdata, off64_t offset, void* buffer, size_t size);
typedef ssize_t (*AMediaDataSourceGetSize)(void* userdata);
typedef void (*AMediaDataSourceClose)(void* userdata);
AMediaDataSource* AMediaDataSource_new(void);
void AMediaDataSource_delete(AMediaDataSource*);
void AMediaDataSource_setUserdata(AMediaDataSource*, void* userdata);
void AMediaDataSource_setReadAt(AMediaDataSource*, AMediaDataSourceReadAt);
void AMediaDataSource_setGetSize(AMediaDataSource*, AMediaDataSourceGetSize);
void AMediaDataSource_setClose(AMediaDataSource*, AMediaDataSourceClose);

// AMediaExtractor
typedef struct AMediaExtractor AMediaExtractor;
typedef enum { AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC, AMEDIAEXTRACTOR_SEEK_NEXT_SYNC, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC } SeekMode;
AMediaExtractor* AMediaExtractor_new(void);
media_status_t AMediaExtractor_delete(AMediaExtractor*);
media_status_t AMediaExtractor_setDataSource(AMediaExtractor*, const char* location);
media_status_t AMediaExtractor_setDataSourceFd(AMediaExtractor*, int fd, off64_t offset, off64_t length);
media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor*, AMediaDataSource* src);
size_t AMediaExtractor_getTrackCount(AMediaExtractor*);
AMediaFormat* AMediaExtractor_getTrackFormat(AMediaExtractor*, size_t idx);
media_status_t AMediaExtractor_selectTrack(AMediaExtractor*, size_t idx);
ssize_t AMediaExtractor_readSampleData(AMediaExtractor*, uint8_t* buffer, size_t capacity);
int64_t AMediaExtractor_getSampleTime(AMediaExtractor*);
int AMediaExtractor_getSampleTrackIndex(AMediaExtractor*);
ssize_t AMediaExtractor_getSampleSize(AMediaExtractor*);
bool AMediaExtractor_advance(AMediaExtractor*);
media_status_t AMediaExtractor_seekTo(AMediaExtractor*, int64_t seekPosUs, SeekMode mode);

// AMediaCodec
typedef struct AMediaCodec AMediaCodec;
typedef struct AMediaCodecBufferInfo {
    int32_t offset;
    int32_t size;
    int64_t presentationTimeUs;
    uint32_t flags;
} AMediaCodecBufferInfo;
enum { AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM = 4 };
enum { AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED = -2 };
AMediaCodec* AMediaCodec_createDecoderByType(const char* mime_type);
media_status_t AMediaCodec_delete(AMediaCodec*);
media_status_t AMediaCodec_configure(AMediaCodec*, const AMediaFormat* format, ANativeWindow* surface, AMediaCrypto* crypto,
                                     uint32_t flags);
media_status_t AMediaCodec_start(AMediaCodec*);
media_status_t AMediaCodec_stop(AMediaCodec*);
media_status_t AMediaCodec_flush(AMediaCodec*);
media_status_t AMediaCodec_getName(AMediaCodec*, char** out_name);
void AMediaCodec_releaseName(AMediaCodec*, char* name);
ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec*, int64_t timeoutUs);
uint8_t* AMediaCodec_getInputBuffer(AMediaCodec*, size_t idx, size_t* out_size);
media_status_t AMediaCodec_queueInputBuffer(AMediaCodec*, size_t idx, off_t offset, size_t size, uint64_t time,
                                            uint32_t flags);
ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec*, AMediaCodecBufferInfo* info, int64_t timeoutUs);
uint8_t* AMediaCodec_getOutputBuffer(AMediaCodec*, size_t idx, size_t* out_size);
AMediaFormat* AMediaCodec_getOutputFormat(AMediaCodec*);
media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec*, size_t idx, bool render);

// AImage / AImageReader
typedef struct AImage AImage;
typedef struct AImageReader AImageReader;
enum { AIMAGE_FORMAT_YUV_420_888 = 0x23 };
void AImage_delete(AImage* image);
media_status_t AImage_getWidth(const AImage* image, int32_t* width);
media_status_t AImage_getHeight(const AImage* image, int32_t* height);
media_status_t AImage_getFormat(const AImage* image, int32_t* format);
media_status_t AImage_getNumberOfPlanes(const AImage* image, int32_t* numPlanes);
media_status_t AImage_getPlanePixelStride(const AImage* image, int planeIdx, int32_t* pixelStride);
media_status_t AImage_getPlaneRowStride(const AImage* image, int planeIdx, int32_t* rowStride);
media_status_t AImage_getPlaneData(const AImage* image, int planeIdx, uint8_t** data, int* dataLength);
media_status_t AImageReader_new(int32_t width, int32_t height, int32_t format, int32_t maxImages, AImageReader** reader);
void AImageReader_delete(AImageReader* reader);
media_status_t AImageReader_getWindow(AImageReader* reader, ANativeWindow** window);
media_status_t AImageReader_acquireNextImage(AImageReader* reader, AImage** image);
media_status_t AImageReader_acquireLatestImage(AImageReader* reader, AImage** image);

#ifdef __cplusplus
}
#endif

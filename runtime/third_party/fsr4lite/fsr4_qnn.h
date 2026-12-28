// Part of Machlator's libmlr_fsr4lite.so. From Winlator-NeuralScale v6 (https://github.com/michaelisomer-cyber/Winlator-NeuralScale,
// commit 6d102e3386093368311ae5a1592a44b04d535591, app/src/main/cpp/fsr4npu/fsr4_qnn.h), GPL-3.0 (LICENSE in this folder).
// Changed for Machlator on 2026-12-19: the calls of other networks are left out; a network description comes from memory. On
// 2026-12-26: a network may go before the others (its context's priority), hold the NPU's power profile, and run while another runs.
//
// Clean-room C declaration of the Qualcomm QNN HTP v81 interface subset and shared-buffer
// helpers for Winlator Ludashi FSR 4.1.1 NPU upscaling.
// Struct layouts match the QAIRT 2.47+ C ABI so builds need zero external QNN headers.
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif


typedef struct wl_fsr4_qnn wl_fsr4_qnn;

// The network description `wpk` (kept until the call returns) as a graph of the phone's Hexagon NPU, with its two pairs of
// tensors at in_offs / out_offs of one shared buffer. The graph is compiled on the phone the first time (some seconds) and
// then kept in <dir>/cache/<cache_name>_<arch>.bin. NULL = wl_fsr4_qnn_last_error().
wl_fsr4_qnn *wl_fsr4_qnn_init_wpack_layout(const char *dir, const uint8_t *wpk, size_t wpk_sz,
                                           const char *cache_name, const char *graph_name,
                                           const char *power_mode, size_t total_ahb_bytes,
                                           const uint64_t in_offs[2], const uint64_t out_offs[2]);
// The same for a network the GPU waits for within the frame: the NPU puts a longer one of this process aside for it.
wl_fsr4_qnn *wl_fsr4_qnn_init_wpack_urgent(const char *dir, const uint8_t *wpk, size_t wpk_sz,
                                           const char *cache_name, const char *graph_name,
                                           const char *power_mode, size_t total_ahb_bytes,
                                           const uint64_t in_offs[2], const uint64_t out_offs[2]);
void        wl_fsr4_qnn_free(wl_fsr4_qnn *q);
const char *wl_fsr4_qnn_last_error(void);
int         wl_fsr4_qnn_set_power_mode(const char *power_mode);
// The power profile stays at `power_mode` whatever wl_fsr4_qnn_set_power_mode() asks for, until NULL lets it go: then the last
// one asked for comes back ("idle" when there was none).
void        wl_fsr4_qnn_hold_power_mode(const char *power_mode);
void        wl_fsr4_pin_worker_non_prime(const char *worker_name);
void       *wl_fsr4_qnn_ahb(const wl_fsr4_qnn *q);     // AHardwareBuffer*, or NULL
void       *wl_fsr4_qnn_mapped(const wl_fsr4_qnn *q);
int         wl_fsr4_qnn_exec_offsets_zc(wl_fsr4_qnn *q, int slot,
                                        uint64_t in_off, uint32_t in_bytes,
                                        uint64_t out_off, uint32_t out_bytes,
                                        int zero_copy, double *out_ms);

// The network description (.wpack): a header, WL_FSR4_PASS0_WB_BYTES of the first pass's weights, tensors, operations, payload.
#define WPK_MAGIC 0x314B505734525346ULL /* "FSR4WPK1" */
enum { WL_FSR4_PASS0_WB_BYTES = 1056u };
enum {
    WPK_TK_APP_WRITE    = 0,
    WPK_TK_APP_READ     = 1,
    WPK_TK_NATIVE       = 2,
    WPK_TK_STATIC_U8    = 3,
    WPK_TK_STATIC_S32   = 4,
    WPK_TK_APP_WRITE_S8 = 5,
    WPK_TK_APP_READ_S8  = 6,
    WPK_TK_NATIVE_S8    = 7,
    WPK_TK_STATIC_S8    = 8,

    WPK_OP_CONV2D         = 1,
    WPK_OP_RELU           = 2,
    WPK_OP_ADD            = 3,
    WPK_OP_CONCAT         = 4,
    WPK_OP_SLICE_CH       = 5,
    WPK_OP_DEPTH_TO_SPACE = 6,
    WPK_OP_CONVERT        = 7,
    WPK_OP_SLICE_HW       = 8,
    WPK_OP_PAD_HW         = 9,
};

typedef struct __attribute__((packed)) {
    uint64_t magic;
    uint32_t version;
    uint32_t in_h, in_w, in_c;
    uint32_t out_h, out_w, out_c;
    uint32_t num_tensors, num_ops;
    uint32_t in_tid;
    float    s_in, s_out;
    uint32_t out_tid, payload_bytes;
} WlWpkHeader;

typedef struct __attribute__((packed)) {
    uint32_t id, kind;
    uint32_t dims[4];
    uint32_t rank;
    float    scale;
    int32_t  offset;
    uint32_t data_offset, data_size;
} WlWpkTensor;

typedef struct __attribute__((packed)) {
    uint32_t op_type;
    uint32_t in_ids[3];
    uint32_t num_ins, out_id;
    uint32_t p0, p1, p2, p3;
} WlWpkOp;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(WlWpkHeader) == 64, "WlWpkHeader size");
_Static_assert(sizeof(WlWpkTensor) == 44, "WlWpkTensor size");
_Static_assert(sizeof(WlWpkOp) == 40, "WlWpkOp size");
#endif


typedef uint64_t Qnn_ErrorHandle_t;
// QnnContext_Config_t: an option and a union of pointers and numbers.
typedef struct {
    uint32_t option;
    union { uint32_t priority; void *custom; uint64_t whole; };
} QnnContext_Config_t;
typedef void    *Qnn_Handle_t;
typedef Qnn_Handle_t Qnn_BackendHandle_t;
typedef Qnn_Handle_t Qnn_ContextHandle_t;
typedef Qnn_Handle_t Qnn_DeviceHandle_t;
typedef Qnn_Handle_t Qnn_GraphHandle_t;
typedef Qnn_Handle_t Qnn_LogHandle_t;
typedef Qnn_Handle_t Qnn_MemHandle_t;
typedef Qnn_Handle_t Qnn_ProfileHandle_t;
typedef Qnn_Handle_t Qnn_SignalHandle_t;
typedef void    *QnnSystemContext_Handle_t;
typedef uint64_t Qnn_ContextBinarySize_t;

enum {
    QNN_SUCCESS_CODE                      = 0,
    QNN_DEFINITION_IMPL_GENERATED         = 0,
    QNN_DEFINITION_DEFINED                = 1,
    QNN_DEFINITION_UNDEFINED              = 0x7FFFFFFF,
    QNN_LOG_LEVEL_ERROR                   = 1,
    QNN_LOG_LEVEL_WARN                    = 2,
    QNN_LOG_LEVEL_INFO                    = 3,
    QNN_TENSOR_VERSION_1                  = 1,
    QNN_TENSOR_VERSION_2                  = 2,
    QNN_TENSOR_TYPE_APP_WRITE             = 0,
    QNN_TENSOR_TYPE_APP_READ              = 1,
    QNN_TENSOR_TYPE_APP_READWRITE         = 2,
    QNN_TENSOR_TYPE_NATIVE                = 3,
    QNN_TENSOR_TYPE_STATIC                = 4,
    QNN_TENSORMEMTYPE_RAW                 = 0,
    QNN_TENSORMEMTYPE_MEMHANDLE           = 1,
    QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER    = 0,
    QNN_DATATYPE_INT_8                    = 0x0008,
    QNN_DATATYPE_INT_32                   = 0x0032,
    QNN_DATATYPE_UINT_8                   = 0x0108,
    QNN_DATATYPE_UINT_32                  = 0x0132,
    QNN_DATATYPE_FLOAT_16                 = 0x0216,
    QNN_DATATYPE_FLOAT_32                 = 0x0232,
    QNN_DATATYPE_SFIXED_POINT_8           = 0x0308,
    QNN_DATATYPE_SFIXED_POINT_32          = 0x0332,
    QNN_DATATYPE_UFIXED_POINT_8           = 0x0408,
    QNN_DATATYPE_BOOL_8                   = 0x0508,
    QNN_PARAMTYPE_SCALAR                  = 0,
    QNN_PARAMTYPE_TENSOR                  = 1,
    QNN_OPCONFIG_VERSION_1                = 1,
    QNN_MEM_TYPE_CUSTOM                   = 2,
    QNN_HTP_MEM_SHARED_BUFFER             = 1,
    QNN_DEVICE_CONFIG_OPTION_CUSTOM       = 0,
    QNN_CONTEXT_CONFIG_OPTION_PRIORITY    = 1,
    QNN_PRIORITY_HIGH                     = 200,
    QNN_HTP_DEVICE_CONFIG_OPTION_SIGNEDPD = 2,
    QNN_HTP_DEVICE_INFRA_TYPE_PERF        = 0,
    QNN_QUANT_ENC_SCALE_OFFSET            = 0,
    QNN_QUANT_ENC_AXIS_SCALE_OFFSET       = 1,
    QNN_QUANT_ENC_BW_AXIS_SCALE_OFFSET    = 3,
    QNN_QUANT_ENC_UNDEFINED               = 0x7FFFFFFF,
    QNN_GRAPH_CONFIG_OPTION_CUSTOM        = 0,
    QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION = 1,
    QNN_HTP_GRAPH_CONFIG_OPTION_VTCM_SIZE = 3,
    QNN_HTP_GRAPH_OPT_FINALIZE_FLAG       = 3,
};

typedef struct { uint32_t major, minor, patch; } Qnn_Version_t;
typedef struct { Qnn_Version_t coreApiVersion; Qnn_Version_t backendApiVersion; } Qnn_ApiVersion_t;
typedef struct { float scale; int32_t offset; } Qnn_ScaleOffset_t;
typedef struct { uint32_t bitwidth; float scale; int32_t offset; } Qnn_BwScaleOffset_t;
typedef struct { int32_t axis; uint32_t numScaleOffsets; Qnn_ScaleOffset_t *scaleOffset; } Qnn_AxisScaleOffset_t;
typedef struct { uint32_t bitwidth; int32_t axis; uint32_t numElements; float *scales; int32_t *offsets; } Qnn_BwAxisScaleOffset_t;
typedef struct { uint32_t *blockSize; Qnn_ScaleOffset_t *scaleOffset; } Qnn_BlockEncoding_t;
typedef struct { float scale; float offset; } Qnn_FloatScaleOffset_t;
typedef struct { uint32_t *blockSize; Qnn_FloatScaleOffset_t *floatScaleOffset; } Qnn_FloatBlockEncoding_t;
typedef struct { uint32_t bitwidth; uint32_t *blockSize; Qnn_FloatScaleOffset_t *floatScaleOffset; } Qnn_BwFloatBlockEncoding_t;

typedef struct {
    uint32_t encodingDefinition;
    uint32_t quantizationEncoding;
    union {
        Qnn_ScaleOffset_t scaleOffsetEncoding;
        Qnn_AxisScaleOffset_t axisScaleOffsetEncoding;
        Qnn_BwScaleOffset_t bwScaleOffsetEncoding;
        Qnn_BwAxisScaleOffset_t bwAxisScaleOffsetEncoding;
        Qnn_BlockEncoding_t blockEncoding;
        void *blockwiseExpansion;
        void *vectorEncoding;
        Qnn_FloatBlockEncoding_t floatBlockEncoding;
        void *bwAxisScaleOffsetMappedEncoding;
        void *bwBlockMappedEncoding;
        void *bwBlockwiseExpansionMappedEncoding;
        Qnn_BwFloatBlockEncoding_t bwFloatBlockEncoding;
        void *microScalingEncoding;
        void *arrayOfEncoding;
    };
} Qnn_QuantizeParams_t;

typedef struct { void *data; uint32_t dataSize; } Qnn_ClientBuffer_t;
typedef struct {
    uint32_t type;
    struct { uint32_t numSpecifiedElements; uint32_t numSparseDimensions; } hybridCoo;
} Qnn_SparseParams_t;

typedef struct {
    uint32_t id;
    const char *name;
    uint32_t type;
    uint32_t dataFormat;
    uint32_t dataType;
    Qnn_QuantizeParams_t quantizeParams;
    uint32_t rank;
    uint32_t *dimensions;
    uint32_t memType;
    union { Qnn_ClientBuffer_t clientBuf; Qnn_MemHandle_t memHandle; };
} Qnn_TensorV1_t;

typedef struct {
    uint32_t id;
    const char *name;
    uint32_t type;
    uint32_t dataFormat;
    uint32_t dataType;
    Qnn_QuantizeParams_t quantizeParams;
    uint32_t rank;
    uint32_t *dimensions;
    uint32_t memType;
    union { Qnn_ClientBuffer_t clientBuf; Qnn_MemHandle_t memHandle; void *retrieveRaw; };
    uint8_t *isDynamicDimensions;
    Qnn_SparseParams_t sparseParams;
    uint8_t isProduced;
} Qnn_TensorV2_t;

typedef struct {
    uint32_t version;
    union { Qnn_TensorV1_t v1; Qnn_TensorV2_t v2; };
} Qnn_Tensor_t;

typedef struct { uint32_t numDim; uint32_t *dimSize; const char *shapeConfig; } Qnn_MemShape_t;

typedef struct {
    Qnn_MemShape_t memShape;
    uint32_t dataType;
    uint32_t memType;
    union {
        struct { int32_t fd; } ionInfo;
        void *customInfo;
        struct { int32_t fd; void *data; } dmaBufInfo;
        void *dx12BufInfo;
    };
} Qnn_MemDescriptor_t;

typedef struct {
    uint32_t type;
    uint64_t size;
    union {
        uint32_t qurtAddress;
        struct { int32_t fd; uint64_t offset; } sharedBufferConfig;
        uint8_t raw[16];
    };
} QnnMemHtp_Descriptor_t;

typedef struct {
    uint32_t option;
    union {
        uint32_t socModel;
        struct { uint32_t deviceId, arch; } arch;
        struct { uint32_t deviceId; bool useSignedProcessDomain; } useSignedProcessDomain;
        struct { uint32_t deviceId; bool useSecureProcessDomain; } useSecureProcessDomain;
        struct { uint32_t deviceId; bool enableAsyncExecute; } asyncExecute;
        void *htpExtension;
    };
} QnnHtpDevice_CustomConfig_t;

typedef struct {
    uint32_t option;
    union { void *customConfig; void *hardwareInfo; };
} QnnDevice_Config_t;

typedef struct {
    uint32_t contextId;
    uint32_t setDcvsEnable, dcvsEnable;
    uint32_t powerMode;
    uint32_t setSleepLatency, sleepLatency;
    uint32_t setSleepDisable, sleepDisable;
    uint32_t setBusParams, busVoltageCornerMin, busVoltageCornerTarget, busVoltageCornerMax;
    uint32_t setCoreParams, coreVoltageCornerMin, coreVoltageCornerTarget, coreVoltageCornerMax;
} QnnHtpPerfInfrastructure_DcvsV3_t;

typedef struct {
    uint32_t hmxPickDefault;
    uint32_t hmxVoltageCornerMin, hmxVoltageCornerTarget, hmxVoltageCornerMax;
    uint32_t hmxPerfMode;
} QnnHtpPerfInfrastructure_HmxV2_t;

typedef struct {
    uint32_t option;
    union {
        QnnHtpPerfInfrastructure_DcvsV3_t dcvsV3Config;
        uint32_t rpcControlLatencyConfig;
        uint32_t rpcPollingTimeConfig;
        uint32_t hmxTimeoutIntervalUsConfig;
        QnnHtpPerfInfrastructure_HmxV2_t hmxV2Config;
        uint32_t raw[16];
    };
} QnnHtpPerfInfrastructure_PowerConfig_t;

enum {
    QNN_HTP_POWER_OPT_DCVS_V3                 = 1,
    QNN_HTP_POWER_OPT_RPC_CONTROL_LATENCY     = 2,
    QNN_HTP_POWER_OPT_RPC_POLLING_TIME        = 3,
    QNN_HTP_POWER_OPT_HMX_TIMEOUT_INTERVAL_US = 4,
    QNN_HTP_POWER_OPT_HMX_V2                  = 5,
    QNN_HTP_POWERMODE_ADJUST_UPDOWN       = 0x01,
    QNN_HTP_POWERMODE_POWER_SAVER         = 0x04,
    QNN_HTP_POWERMODE_PERF                = 0x10,
    QNN_HTP_CLK_PERF_HIGH                 = 0,
    QNN_HTP_CLK_PERF_LOW                  = 1,
    QNN_HTP_VCORNER_DISABLE               = 0x10,
    QNN_HTP_VCORNER_MIN                   = 0x20,
    QNN_HTP_VCORNER_SVS2                  = 0x30,
    QNN_HTP_VCORNER_SVS                   = 0x40,
    QNN_HTP_VCORNER_NOM                   = 0x60,
    QNN_HTP_VCORNER_TURBO                 = 0x80,
    QNN_HTP_VCORNER_MAX                   = 0xA0,
    QNN_HTP_EXP_VCORNER_DISABLE           = 0,
    QNN_HTP_EXP_VCORNER_MIN               = 0x100,
    QNN_HTP_EXP_VCORNER_LOW_SVS           = 0x140,
    QNN_HTP_EXP_VCORNER_SVS               = 0x180,
    QNN_HTP_EXP_VCORNER_NOM               = 0x200,
    QNN_HTP_EXP_VCORNER_TUR               = 0x280,
    QNN_HTP_EXP_VCORNER_MAX               = 0xFFFF,
};

typedef Qnn_ErrorHandle_t (*QnnHtpPerf_CreatePowerConfigIdFn_t)(uint32_t deviceId, uint32_t coreId, uint32_t *powerConfigId);
typedef Qnn_ErrorHandle_t (*QnnHtpPerf_DestroyPowerConfigIdFn_t)(uint32_t powerConfigId);
typedef Qnn_ErrorHandle_t (*QnnHtpPerf_SetPowerConfigFn_t)(uint32_t powerConfigId, const QnnHtpPerfInfrastructure_PowerConfig_t **config);
typedef Qnn_ErrorHandle_t (*QnnHtpPerf_SetMemoryConfigFn_t)(uint32_t deviceId, uint32_t coreId, const void **config);

typedef struct {
    QnnHtpPerf_CreatePowerConfigIdFn_t createPowerConfigId;
    QnnHtpPerf_DestroyPowerConfigIdFn_t destroyPowerConfigId;
    QnnHtpPerf_SetPowerConfigFn_t setPowerConfig;
    QnnHtpPerf_SetMemoryConfigFn_t setMemoryConfig;
} QnnHtpDevice_PerfInfrastructure_t;

typedef struct {
    uint32_t infraType;
    union { QnnHtpDevice_PerfInfrastructure_t perfInfra; };
} QnnHtpDevice_Infrastructure_t;

typedef void (*QnnLog_Callback_t)(const char *fmt, uint32_t level, uint64_t timestamp, va_list args);

typedef struct {
    const char *graphName;
    uint32_t numGraphInputs; Qnn_Tensor_t *graphInputs;
    uint32_t numGraphOutputs; Qnn_Tensor_t *graphOutputs;
} QnnSystemContext_GraphInfoV1_t;

typedef struct {
    const char *graphName;
    uint32_t numGraphInputs; Qnn_Tensor_t *graphInputs;
    uint32_t numGraphOutputs; Qnn_Tensor_t *graphOutputs;
    uint32_t numUpdateableTensors; Qnn_Tensor_t *updateableTensors;
} QnnSystemContext_GraphInfoV2_t;

typedef struct {
    const char *graphName;
    uint32_t numGraphInputs; Qnn_Tensor_t *graphInputs;
    uint32_t numGraphOutputs; Qnn_Tensor_t *graphOutputs;
    uint32_t numUpdateableTensors; Qnn_Tensor_t *updateableTensors;
    uint32_t graphBlobInfoSize; void *graphBlobInfo;
    uint32_t startOpIndex; uint32_t endOpIndex;
} QnnSystemContext_GraphInfoV3_t;

typedef struct {
    uint32_t version;
    union {
        QnnSystemContext_GraphInfoV1_t graphInfoV1;
        QnnSystemContext_GraphInfoV2_t graphInfoV2;
        QnnSystemContext_GraphInfoV3_t graphInfoV3;
    };
} QnnSystemContext_GraphInfo_t;

typedef struct {
    uint32_t backendId; const char *buildId;
    Qnn_Version_t coreApiVersion; Qnn_Version_t backendApiVersion;
    const char *socVersion;
    Qnn_Version_t hwInfoBlobVersion; Qnn_Version_t contextBlobVersion;
    uint32_t hwInfoBlobSize; void *hwInfoBlob;
    uint64_t contextBlobSize;
    uint32_t numContextTensors; Qnn_Tensor_t *contextTensors;
    uint32_t numGraphs; QnnSystemContext_GraphInfo_t *graphs;
} QnnSystemContext_BinaryInfoV1_t;

typedef struct {
    uint32_t backendId; const char *buildId;
    Qnn_Version_t coreApiVersion; Qnn_Version_t backendApiVersion;
    const char *socVersion;
    Qnn_Version_t hwInfoBlobVersion; Qnn_Version_t contextBlobVersion;
    uint32_t hwInfoBlobSize; void *hwInfoBlob;
    uint64_t contextBlobSize;
    uint32_t numContextTensors; Qnn_Tensor_t *contextTensors;
    uint32_t numGraphs; QnnSystemContext_GraphInfo_t *graphs;
    void *platformInfo;
} QnnSystemContext_BinaryInfoV2_t;

typedef struct {
    uint32_t backendId; const char *buildId;
    Qnn_Version_t coreApiVersion; Qnn_Version_t backendApiVersion;
    const char *socVersion;
    Qnn_Version_t contextBlobVersion;
    uint64_t contextBlobSize;
    uint32_t numContextTensors; Qnn_Tensor_t *contextTensors;
    uint32_t numGraphs; QnnSystemContext_GraphInfo_t *graphs;
    void *platformInfo;
    uint32_t contextMetadataSize; void *contextMetadata;
    uint32_t socModel;
} QnnSystemContext_BinaryInfoV3_t;

typedef struct {
    uint32_t version;
    union {
        QnnSystemContext_BinaryInfoV1_t contextBinaryInfoV1;
        QnnSystemContext_BinaryInfoV2_t contextBinaryInfoV2;
        QnnSystemContext_BinaryInfoV3_t contextBinaryInfoV3;
    };
} QnnSystemContext_BinaryInfo_t;

typedef struct {
    Qnn_ErrorHandle_t (*systemContextCreate)(QnnSystemContext_Handle_t *sysCtxHandle);
    Qnn_ErrorHandle_t (*systemContextGetBinaryInfo)(QnnSystemContext_Handle_t sysCtxHandle, void *binaryBuffer, uint64_t binaryBufferSize,
                                                    const QnnSystemContext_BinaryInfo_t **binaryInfo, Qnn_ContextBinarySize_t *binaryInfoSize);
    Qnn_ErrorHandle_t (*systemContextGetMetaData)(QnnSystemContext_Handle_t sysCtxHandle, const void *binaryBuffer, uint64_t binaryBufferSize,
                                                  const QnnSystemContext_BinaryInfo_t **binaryInfo);
    Qnn_ErrorHandle_t (*systemContextFree)(QnnSystemContext_Handle_t sysCtxHandle);
    void (*reserved_slot[22])(void);
} QnnSystemInterface_ImplV1_11_t;

typedef struct {
    uint32_t backendId;
    const char *providerName;
    Qnn_Version_t systemApiVersion;
    union { QnnSystemInterface_ImplV1_11_t v1_11; };
} QnnSystemInterface_t;

typedef struct {
    uint32_t dataType;
    union {
        float floatValue;
        double doubleValue;
        uint64_t uint64Value;
        int64_t int64Value;
        uint32_t uint32Value;
        int32_t int32Value;
        uint16_t uint16Value;
        int16_t int16Value;
        uint8_t uint8Value;
        int8_t int8Value;
        uint8_t bool8Value;
        const char *stringValue;
    };
} Qnn_Scalar_t;

typedef struct {
    uint32_t paramType;
    const char *name;
    union {
        Qnn_Scalar_t scalarParam;
        Qnn_Tensor_t tensorParam;
    };
} Qnn_Param_t;

typedef struct {
    const char *name;
    const char *packageName;
    const char *typeName;
    uint32_t numOfParams;
    Qnn_Param_t *params;
    uint32_t numOfInputs;
    Qnn_Tensor_t *inputTensors;
    uint32_t numOfOutputs;
    Qnn_Tensor_t *outputTensors;
} Qnn_OpConfigV1_t;

typedef struct {
    uint32_t version;
    union {
        Qnn_OpConfigV1_t v1;
    };
} Qnn_OpConfig_t;

typedef struct {
    uint32_t option;
    union {
        struct { uint32_t type; float floatValue; } optimizationOption;
        uint32_t precision;
        uint32_t vtcmSizeInMB;
        uint64_t raw[4];
    };
} QnnHtpGraph_CustomConfig_t;

typedef struct {
    uint32_t option;
    union {
        void *customConfig;
        uint32_t priority;
    };
} QnnGraph_Config_t;

typedef struct {
    void (*propertyHasCapability)(void);
    Qnn_ErrorHandle_t (*backendCreate)(Qnn_LogHandle_t logger, const void **config, Qnn_BackendHandle_t *backend);
    void (*backendSetConfig)(void);
    void (*backendGetApiVersion)(void);
    void (*backendGetBuildId)(void);
    void (*backendRegisterOpPackage)(void);
    void (*backendGetSupportedOperations)(void);
    void (*backendValidateOpConfig)(void);
    Qnn_ErrorHandle_t (*backendFree)(Qnn_BackendHandle_t backend);
    Qnn_ErrorHandle_t (*contextCreate)(Qnn_BackendHandle_t backend, Qnn_DeviceHandle_t device, const void **config, Qnn_ContextHandle_t *context);
    void (*contextSetConfig)(void);
    Qnn_ErrorHandle_t (*contextGetBinarySize)(Qnn_ContextHandle_t context, Qnn_ContextBinarySize_t *binaryBufferSize);
    Qnn_ErrorHandle_t (*contextGetBinary)(Qnn_ContextHandle_t context, void *binaryBuffer, Qnn_ContextBinarySize_t binaryBufferSize, Qnn_ContextBinarySize_t *writtenBufferSize);
    Qnn_ErrorHandle_t (*contextCreateFromBinary)(Qnn_BackendHandle_t backend, Qnn_DeviceHandle_t device, const void **config, const void *binaryBuffer,
                                                 Qnn_ContextBinarySize_t binaryBufferSize, Qnn_ContextHandle_t *context, Qnn_ProfileHandle_t profile);
    Qnn_ErrorHandle_t (*contextFree)(Qnn_ContextHandle_t context, Qnn_ProfileHandle_t profile);
    Qnn_ErrorHandle_t (*graphCreate)(Qnn_ContextHandle_t contextHandle, const char *graphName, const QnnGraph_Config_t **config, Qnn_GraphHandle_t *graphHandle);
    void (*graphCreateSubgraph)(void);
    void (*graphSetConfig)(void);
    Qnn_ErrorHandle_t (*graphAddNode)(Qnn_GraphHandle_t graphHandle, Qnn_OpConfig_t opConfig);
    Qnn_ErrorHandle_t (*graphFinalize)(Qnn_GraphHandle_t graphHandle, Qnn_ProfileHandle_t profileHandle, Qnn_SignalHandle_t signalHandle);
    Qnn_ErrorHandle_t (*graphRetrieve)(Qnn_ContextHandle_t contextHandle, const char *graphName, Qnn_GraphHandle_t *graphHandle);
    Qnn_ErrorHandle_t (*graphExecute)(Qnn_GraphHandle_t graphHandle, const Qnn_Tensor_t *inputs, uint32_t numInputs,
                                      Qnn_Tensor_t *outputs, uint32_t numOutputs, Qnn_ProfileHandle_t profileHandle, Qnn_SignalHandle_t signalHandle);
    void (*graphExecuteAsync)(void);
    void (*tensorCreateContextTensor)(void);
    Qnn_ErrorHandle_t (*tensorCreateGraphTensor)(Qnn_GraphHandle_t graph, Qnn_Tensor_t *tensor);
    Qnn_ErrorHandle_t (*logCreate)(QnnLog_Callback_t callback, uint32_t maxLogLevel, Qnn_LogHandle_t *logger);
    void (*logSetLogLevel)(void);
    Qnn_ErrorHandle_t (*logFree)(Qnn_LogHandle_t logger);
    void (*profile_slots[7])(void);
    Qnn_ErrorHandle_t (*memRegister)(Qnn_ContextHandle_t context, const Qnn_MemDescriptor_t *memDescriptors, uint32_t numDescriptors, Qnn_MemHandle_t *memHandles);
    Qnn_ErrorHandle_t (*memDeRegister)(const Qnn_MemHandle_t *memHandles, uint32_t numHandles);
    void (*deviceGetPlatformInfo)(void);
    void (*deviceFreePlatformInfo)(void);
    Qnn_ErrorHandle_t (*deviceGetInfrastructure)(const QnnHtpDevice_Infrastructure_t **deviceInfra);
    Qnn_ErrorHandle_t (*deviceCreate)(Qnn_LogHandle_t logger, const QnnDevice_Config_t **config, Qnn_DeviceHandle_t *device);
    void (*deviceSetConfig)(void);
    void (*deviceGetInfo)(void);
    Qnn_ErrorHandle_t (*deviceFree)(Qnn_DeviceHandle_t device);
    void (*tail_slots[28])(void);
} QnnInterface_ImplV2_36_t;

typedef struct {
    uint32_t backendId;
    const char *providerName;
    Qnn_ApiVersion_t apiVersion;
    union { QnnInterface_ImplV2_36_t v2_36; };
} QnnInterface_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(Qnn_ScaleOffset_t) == 8, "Qnn_ScaleOffset_t size");
_Static_assert(sizeof(Qnn_QuantizeParams_t) == 40, "Qnn_QuantizeParams_t size");
_Static_assert(sizeof(Qnn_SparseParams_t) == 12, "Qnn_SparseParams_t size");
_Static_assert(sizeof(QnnMemHtp_Descriptor_t) == 32, "QnnMemHtp_Descriptor_t size");
_Static_assert(sizeof(QnnHtpPerfInfrastructure_PowerConfig_t) == 68, "QnnHtpPerfInfrastructure_PowerConfig_t size");
_Static_assert(sizeof(QnnSystemInterface_ImplV1_11_t) == 26 * sizeof(void *), "QnnSystemInterface_ImplV1_11_t size");
_Static_assert(sizeof(QnnInterface_ImplV2_36_t) == 72 * sizeof(void *), "QnnInterface_ImplV2_36_t size");
#endif

#ifdef __cplusplus
}
#endif

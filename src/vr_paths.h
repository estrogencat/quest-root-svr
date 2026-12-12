#pragma once
// two steamvr interfaces that aren't in the public openvr_driver.h, but that room view needs:
// frames go through a block queue, and each frame's details through paths.
// layouts match openvr's c api (openvr_capi.h).

#include <openvr_driver.h>

namespace vr {

typedef uint64_t PathHandle_t;

struct PathWrite_t {
    PathHandle_t ulPath;
    EPropertyWriteType writeType;
    ETrackedPropertyError eSetError;
    void* pvBuffer;
    uint32_t unBufferSize;
    PropertyTypeTag_t unTag;
    ETrackedPropertyError eError;
    const char* pszPath;
};

struct PathRead_t {
    PathHandle_t ulPath;
    void* pvBuffer;
    uint32_t unBufferSize;
    PropertyTypeTag_t unTag;
    uint32_t unRequiredBufferSize;
    ETrackedPropertyError eError;
    const char* pszPath;
};

enum EBlockQueueError {
    BlockQueueError_None = 0,
    BlockQueueError_QueueAlreadyExists = 1,
    BlockQueueError_QueueNotFound = 2,
    BlockQueueError_BlockNotAvailable = 3,
    BlockQueueError_InvalidHandle = 4,
    BlockQueueError_InvalidParam = 5,
    BlockQueueError_ParamMismatch = 6,
    BlockQueueError_InternalError = 7,
    BlockQueueError_AlreadyInitialized = 8,
    BlockQueueError_OperationIsServerOnly = 9,
    BlockQueueError_TooManyConnections = 10,
};

enum EBlockQueueReadType {
    BlockQueueRead_Latest = 0,
    BlockQueueRead_New = 1,
    BlockQueueRead_Next = 2,
};

class IVRPaths {
public:
    virtual ETrackedPropertyError ReadPathBatch(PropertyContainerHandle_t ulRootHandle, PathRead_t* pBatch, uint32_t unBatchEntryCount) = 0;
    virtual ETrackedPropertyError WritePathBatch(PropertyContainerHandle_t ulRootHandle, PathWrite_t* pBatch, uint32_t unBatchEntryCount) = 0;
    virtual ETrackedPropertyError StringToHandle(PathHandle_t* pHandle, const char* pchPath) = 0;
    virtual ETrackedPropertyError HandleToString(PathHandle_t pHandle, const char* pchBuffer, uint32_t unBufferSize, uint32_t* punBufferSizeUsed) = 0;
};

class IVRBlockQueue {
public:
    virtual EBlockQueueError Create(PropertyContainerHandle_t* pulQueueHandle, const char* pchPath, uint32_t unBlockDataSize, uint32_t unBlockHeaderSize, uint32_t unBlockCount, uint32_t unFlags) = 0;
    virtual EBlockQueueError Connect(PropertyContainerHandle_t* pulQueueHandle, const char* pchPath) = 0;
    virtual EBlockQueueError Destroy(PropertyContainerHandle_t ulQueueHandle) = 0;
    virtual EBlockQueueError AcquireWriteOnlyBlock(PropertyContainerHandle_t ulQueueHandle, PropertyContainerHandle_t* pulBlockHandle, void** ppvBuffer) = 0;
    virtual EBlockQueueError ReleaseWriteOnlyBlock(PropertyContainerHandle_t ulQueueHandle, PropertyContainerHandle_t ulBlockHandle) = 0;
    virtual EBlockQueueError WaitAndAcquireReadOnlyBlock(PropertyContainerHandle_t ulQueueHandle, PropertyContainerHandle_t* pulBlockHandle, void** ppvBuffer, EBlockQueueReadType eReadType, uint32_t unTimeoutMs) = 0;
    virtual EBlockQueueError AcquireReadOnlyBlock(PropertyContainerHandle_t ulQueueHandle, PropertyContainerHandle_t* pulBlockHandle, void** ppvBuffer, EBlockQueueReadType eReadType) = 0;
    virtual EBlockQueueError ReleaseReadOnlyBlock(PropertyContainerHandle_t ulQueueHandle, PropertyContainerHandle_t ulBlockHandle) = 0;
    virtual EBlockQueueError QueueHasReader(PropertyContainerHandle_t ulQueueHandle, bool* pbHasReaders) = 0;
};

static const char* const IVRPaths_Version = "IVRPaths_001";
static const char* const IVRBlockQueue_Version = "IVRBlockQueue_005";

inline IVRPaths* VRPaths() {
    static IVRPaths* p = nullptr;
    if (!p) p = (IVRPaths*)VRDriverContext()->GetGenericInterface(IVRPaths_Version, nullptr);
    return p;
}

inline IVRBlockQueue* VRBlockQueue() {
    static IVRBlockQueue* q = nullptr;
    if (!q) q = (IVRBlockQueue*)VRDriverContext()->GetGenericInterface(IVRBlockQueue_Version, nullptr);
    return q;
}

}  // namespace vr

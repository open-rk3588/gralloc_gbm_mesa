/*
 * Copyright (C) 2025  Levi Marvin (LIU, YUANCHEN) <levimarvin@icloud.com>
 *
 * Authors:
 *      Levi Marvin (LIU, YUANCHEN) <levimarvin@icloud.com>
 */

#ifndef GRALLOC_GBM_MESA_STABLEC_MAPPER_MAPPER_CPP_
#define GRALLOC_GBM_MESA_STABLEC_MAPPER_MAPPER_CPP_

#include "Mapper.h"

#define LOG_TAG "mapper.gm"

#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidl/android/hardware/graphics/common/StandardMetadataType.h>
#include <android-base/unique_fd.h>
#include <android/hardware/graphics/mapper/IMapper.h>
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <android/hardware/graphics/mapper/utils/IMapperProvider.h>
#include <cutils/native_handle.h>
#include <gralloctypes/Gralloc4.h>
#include <mutex>
#include <unordered_map>
#include <string.h>
#include <sync/sync.h>

#include "gralloc_gbm_mesa.h"
#include "log.h"

// Helper function to validate buffer handle
static bool isValidBufferHandle(buffer_handle_t handle) {
    if (!handle) return false;
    gralloc_handle_t* hnd = gralloc_handle(handle);
    if (!hnd) return false;
    if (hnd->magic != GRALLOC_HANDLE_MAGIC) {
        log_e("Invalid buffer handle magic: 0x%x (expected 0x%x)", hnd->magic, GRALLOC_HANDLE_MAGIC);
        return false;
    }
    if (hnd->version != GRALLOC_HANDLE_VERSION) {
        log_e("Invalid buffer handle version: %d (expected %d)", hnd->version, GRALLOC_HANDLE_VERSION);
        return false;
    }
    if (hnd->prime_fd < 0) {
        log_e("Invalid prime_fd: %d", hnd->prime_fd);
        return false;
    }
    return true;
}

using aidl::android::hardware::graphics::common::BlendMode;
using aidl::android::hardware::graphics::common::Dataspace;
using aidl::android::hardware::graphics::common::Cta861_3;
using aidl::android::hardware::graphics::common::Smpte2086;

using namespace aidl::android::hardware::graphics::common;
using namespace android::hardware::graphics::mapper;
using aidl::android::hardware::graphics::allocator::BufferDescriptorInfo;
using android::base::unique_fd;

#define REQUIRE_DRIVER()                                           \
    if (!mInitialized) {                                           \
        log_e("Failed to %s. Driver is uninitialized.", __func__); \
        return AIMAPPER_ERROR_NO_RESOURCES;                        \
    }

#define VALIDATE_BUFFER_HANDLE(bufferHandle)                    \
    if (!isValidBufferHandle(bufferHandle)) {                   \
        log_e("Failed to %s. Invalid buffer_handle_t.", __func__); \
        return AIMAPPER_ERROR_BAD_BUFFER;                       \
    }

#define VALIDATE_DRIVER_AND_BUFFER_HANDLE(bufferHandle) \
    REQUIRE_DRIVER()                                    \
    VALIDATE_BUFFER_HANDLE(bufferHandle)

constexpr const char* STANDARD_METADATA_NAME =
        "android.hardware.graphics.common.StandardMetadataType";

static bool isStandardMetadata(AIMapper_MetadataType metadataType) {
    return strcmp(STANDARD_METADATA_NAME, metadataType.name) == 0;
}

int getPlaneLayouts(uint32_t gbmFormat, std::vector<PlaneLayout>* outPlaneLayouts);

// We store the all of metadata with a K,V map [int, struct gralloc_metadata] named gralloc_metadata_prime_fd_map.
static std::unordered_map<int, struct gralloc_metadata *> gralloc_metadata_prime_fd_map;
static std::mutex gralloc_metadata_mutex;

// Use the existing metadata or create it if it doesn't exist.
static int createMetadata(gralloc_handle_t *handle, struct gralloc_metadata **outMetadata) {
    if (!handle || handle->prime_fd < 0) {
        log_e("Invalid handle or prime_fd for metadata creation");
        return -EINVAL;
    }

    std::lock_guard<std::mutex> lock(gralloc_metadata_mutex);
    auto it = gralloc_metadata_prime_fd_map.find(handle->prime_fd);
    gralloc_metadata_t *md = (it != gralloc_metadata_prime_fd_map.end()) ? it->second : nullptr;
    if (!md) {
        log_d("Could not found metadata for handle (fd=%d), create new one.", handle->prime_fd);
        try {
            md = new gralloc_metadata {
                .prime_fd = handle->prime_fd,
                .blend_mode = BlendMode::NONE,
                .dataspace = Dataspace::UNKNOWN,
                .cta861_3 = {},
                .smpte2086 = {},
            };
            gralloc_metadata_prime_fd_map[handle->prime_fd] = md;
        } catch (const std::bad_alloc& e) {
            log_e("Failed to allocate metadata for handle (fd=%d): %s", handle->prime_fd, e.what());
            return -ENOMEM;
        }
    }
    *outMetadata = md;
    return 0;
}

class GbmMesaMapperV5 final : public vendor::mapper::IMapperV5Impl {
  private:
    bool mInitialized = false;

  public:
    GbmMesaMapperV5() {
        if (gralloc_gbm_device_init() > 0) {
            mInitialized = true;
        } else {
            log_e("Failed to initialize GBM device (Mapper V5)");
        }
    }

    ~GbmMesaMapperV5() override {
        // Clean up all metadata on destruction
        std::lock_guard<std::mutex> lock(gralloc_metadata_mutex);
        for (auto& pair : gralloc_metadata_prime_fd_map) {
            delete pair.second;
        }
        gralloc_metadata_prime_fd_map.clear();
        log_i("GbmMesaMapperV5 destructor: cleaned up all metadata");
    }

    AIMapper_Error importBuffer(const native_handle_t* _Nonnull handle,
                                buffer_handle_t _Nullable* _Nonnull outBufferHandle) override;

    AIMapper_Error freeBuffer(buffer_handle_t _Nonnull buffer) override;

    AIMapper_Error getTransportSize(buffer_handle_t _Nonnull buffer, uint32_t* _Nonnull outNumFds,
                                    uint32_t* _Nonnull outNumInts) override;

    AIMapper_Error lock(buffer_handle_t _Nonnull buffer, uint64_t cpuUsage, ARect accessRegion,
                        int acquireFence, void* _Nullable* _Nonnull outData) override;

    AIMapper_Error unlock(buffer_handle_t _Nonnull buffer, int* _Nonnull releaseFence) override;

    AIMapper_Error flushLockedBuffer(buffer_handle_t _Nonnull buffer) override;

    AIMapper_Error rereadLockedBuffer(buffer_handle_t _Nonnull buffer) override;

    int32_t getMetadata(buffer_handle_t _Nonnull buffer, AIMapper_MetadataType metadataType,
                        void* _Nonnull outData, size_t outDataSize) override;

    int32_t getStandardMetadata(buffer_handle_t _Nonnull buffer, int64_t standardMetadataType,
                                void* _Nonnull outData, size_t outDataSize) override;

    AIMapper_Error setMetadata(const native_handle_t* buffer, AIMapper_MetadataType metadataType,
                               const void* _Nonnull metadata, size_t metadataSize) override;

    AIMapper_Error setStandardMetadata(buffer_handle_t _Nonnull buffer,
                                       int64_t standardMetadataType, const void* _Nonnull metadata,
                                       size_t metadataSize) override;

    AIMapper_Error listSupportedMetadataTypes(
            const AIMapper_MetadataTypeDescription* _Nullable* _Nonnull outDescriptionList,
            size_t* _Nonnull outNumberOfDescriptions) override;

    AIMapper_Error dumpBuffer(buffer_handle_t _Nonnull bufferHandle,
                              AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback,
                              void* _Null_unspecified context) override;

    AIMapper_Error dumpAllBuffers(AIMapper_BeginDumpBufferCallback _Nonnull beginDumpBufferCallback,
                                  AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback,
                                  void* _Null_unspecified context) override;

    AIMapper_Error getReservedRegion(buffer_handle_t _Nonnull buffer,
                                     void* _Nullable* _Nonnull outReservedRegion,
                                     uint64_t* _Nonnull outReservedSize) override;

  private:
    template <typename F, StandardMetadataType TYPE>
    int32_t getStandardMetadata(buffer_handle_t handle, F&& provide,
                                StandardMetadata<TYPE>);

    template <StandardMetadataType TYPE>
    AIMapper_Error setStandardMetadata(buffer_handle_t handle,
                                       typename StandardMetadata<TYPE>::value_type&& value);

    void dumpBuffer(
            buffer_handle_t handle,
            std::function<void(AIMapper_MetadataType, const std::vector<uint8_t>&)> callback);
};

void GbmMesaMapperV5::dumpBuffer(
        buffer_handle_t handle,
        std::function<void(AIMapper_MetadataType, const std::vector<uint8_t>&)> callback) {
    gralloc_handle_t* hnd = gralloc_handle(handle);
    if (!hnd) {
        log_e("Failed to dump buffer. Invalid handle.");
        return;
    }

    // Dump basic buffer information
    auto dumpMetadata = [&](StandardMetadataType type, const auto& data) {
        AIMapper_MetadataType metadataType = {STANDARD_METADATA_NAME, static_cast<int64_t>(type)};
        std::vector<uint8_t> buffer(sizeof(data));
        memcpy(buffer.data(), &data, sizeof(data));
        callback(metadataType, buffer);
    };

    // Dump key metadata
    dumpMetadata(StandardMetadataType::BUFFER_ID, reinterpret_cast<uint64_t>(handle));
    dumpMetadata(StandardMetadataType::WIDTH, static_cast<int32_t>(hnd->width));
    dumpMetadata(StandardMetadataType::HEIGHT, static_cast<int32_t>(hnd->height));
    dumpMetadata(StandardMetadataType::PIXEL_FORMAT_REQUESTED, static_cast<PixelFormat>(hnd->format));
    dumpMetadata(StandardMetadataType::USAGE, static_cast<BufferUsage>(hnd->usage));
    
    // Dump stride
    auto stride = gralloc_gm_android_caculate_pixel_stride(hnd->format, hnd->stride);
    dumpMetadata(StandardMetadataType::STRIDE, static_cast<int32_t>(stride));

    log_d("Dumped buffer metadata for handle (fd=%d, size=%dx%d, format=%d)", 
          hnd->prime_fd, hnd->width, hnd->height, hnd->format);
}

AIMapper_Error GbmMesaMapperV5::importBuffer(
        const native_handle_t* _Nonnull bufferHandle,
        buffer_handle_t _Nullable* _Nonnull outBufferHandle) {
    REQUIRE_DRIVER()

    if (!bufferHandle || bufferHandle->numFds == 0) {
        log_e("Failed to importBuffer. Bad handle.");
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    // Validate the handle structure before import
    if (bufferHandle->numFds != GRALLOC_HANDLE_NUM_FDS || 
        bufferHandle->numInts != GRALLOC_HANDLE_NUM_INTS) {
        log_e("Failed to importBuffer. Invalid handle format (fds=%d, ints=%d)", 
              bufferHandle->numFds, bufferHandle->numInts);
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    gralloc_handle_t* hnd = gralloc_handle(bufferHandle);
    if (!hnd || hnd->magic != GRALLOC_HANDLE_MAGIC || hnd->version != GRALLOC_HANDLE_VERSION) {
        log_e("Failed to importBuffer. Invalid gralloc handle");
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    native_handle_t* importedBufferHandle = native_handle_clone(bufferHandle);
    if (!importedBufferHandle) {
        log_e("Failed to importBuffer. Handle clone failed: %s.", strerror(errno));
        return AIMAPPER_ERROR_NO_RESOURCES;
    }

    // Import buffer into GBM
    log_v("Importing buffer to GBM (fd=%d, %dx%d, format=%d)...", 
          hnd->prime_fd, hnd->width, hnd->height, hnd->format);
    int ret = gralloc_gm_buffer_import(importedBufferHandle);
    if (ret) {
        log_e("gralloc_gm_buffer_import failed, ret=%d", ret);
        native_handle_close(importedBufferHandle);
        native_handle_delete(importedBufferHandle);
        return AIMAPPER_ERROR_NO_RESOURCES;
    }

    log_v("Successfully imported buffer (fd=%d)", hnd->prime_fd);
    *outBufferHandle = importedBufferHandle;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::freeBuffer(buffer_handle_t _Nonnull buffer) {
    VALIDATE_DRIVER_AND_BUFFER_HANDLE(buffer)
    gralloc_handle_t *hnd = gralloc_handle(buffer);

    if (!hnd || hnd->prime_fd < 0) {
        log_e("Invalid handle for freeBuffer");
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    // Thread-safe metadata cleanup
    {
        std::lock_guard<std::mutex> lock(gralloc_metadata_mutex);
        auto it_meta = gralloc_metadata_prime_fd_map.find(hnd->prime_fd);
        if (it_meta != gralloc_metadata_prime_fd_map.end()) {
            delete it_meta->second;
            gralloc_metadata_prime_fd_map.erase(it_meta);
            log_d("Freed metadata for handle (fd=%d)", hnd->prime_fd);
        }
    }
    
    int ret = gralloc_gm_buffer_free(buffer);
    if (ret) {
        log_e("Failed to free buffer in GBM: %d", ret);
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    native_handle_close(buffer);
    native_handle_delete(const_cast<native_handle_t*>(buffer));
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::getTransportSize(buffer_handle_t _Nonnull bufferHandle,
                                                     uint32_t* _Nonnull outNumFds,
                                                     uint32_t* _Nonnull outNumInts) {
    VALIDATE_DRIVER_AND_BUFFER_HANDLE(bufferHandle)
    *outNumFds = bufferHandle->numFds;
    *outNumInts = bufferHandle->numInts;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::lock(buffer_handle_t _Nonnull bufferHandle, uint64_t cpuUsage,
                                         ARect region, int acquireFenceRawFd,
                                         void* _Nullable* _Nonnull outData) {
    unique_fd acquireFence(acquireFenceRawFd);
    VALIDATE_DRIVER_AND_BUFFER_HANDLE(bufferHandle)
    
    if (cpuUsage == 0) {
        log_e("Failed to lock. Bad cpu usage: %" PRIu64 ".", cpuUsage);
        return AIMAPPER_ERROR_BAD_VALUE;
    }

    // Validate region bounds
    gralloc_handle_t* hnd = gralloc_handle(bufferHandle);
    if (!hnd) {
        log_e("Failed to lock. Invalid gralloc handle.");
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    if (region.left < 0 || region.top < 0 || 
        region.right > static_cast<int32_t>(hnd->width) || 
        region.bottom > static_cast<int32_t>(hnd->height) ||
        region.left >= region.right || region.top >= region.bottom) {
        log_e("Failed to lock. Invalid region [%d,%d,%d,%d] for buffer %dx%d", 
              region.left, region.top, region.right, region.bottom, hnd->width, hnd->height);
        return AIMAPPER_ERROR_BAD_VALUE;
    }

    // Wait for acquire fence if provided
    if (acquireFence.get() >= 0) {
        int ret = sync_wait(acquireFence.get(), 3000); // 3 second timeout
        if (ret < 0) {
            log_e("Failed to wait for acquire fence: %s", strerror(errno));
            return AIMAPPER_ERROR_BAD_VALUE;
        }
    }

    int usage = static_cast<int>(cpuUsage);
    int ret = gralloc_gbm_bo_lock(bufferHandle, usage, 
                                 region.left, region.top, 
                                 region.right - region.left, 
                                 region.bottom - region.top, 
                                 outData);
    if (ret) {
        log_e("Failed to lock buffer: %d", ret);
        return AIMAPPER_ERROR_BAD_VALUE;
    }

    log_v("Successfully locked buffer (fd=%d) region [%d,%d,%d,%d] usage=0x%" PRIx64, 
          hnd->prime_fd, region.left, region.top, region.right, region.bottom, cpuUsage);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::unlock(buffer_handle_t _Nonnull buffer,
                                           int* _Nonnull releaseFence) {
    VALIDATE_DRIVER_AND_BUFFER_HANDLE(buffer)
    int ret = gralloc_gbm_bo_unlock(buffer);
    if (ret) {
        log_e("Failed to unlock buffer: %d", ret);
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    
    *releaseFence = -1; // Fences not supported
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::flushLockedBuffer(buffer_handle_t _Nonnull buffer) {
    log_w("flushLockedBuffer() required, but not implemented");
    // No-op for GBM Mesa
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::rereadLockedBuffer(buffer_handle_t _Nonnull buffer) {
    log_w("rereadLockedBuffer() required, but not implemented");
    // No-op for GBM Mesa
    return AIMAPPER_ERROR_NONE;
}

int32_t GbmMesaMapperV5::getMetadata(buffer_handle_t _Nonnull buffer,
                                         AIMapper_MetadataType metadataType, void* _Nonnull outData,
                                         size_t outDataSize) {
    if (isStandardMetadata(metadataType)) {
        return getStandardMetadata(buffer, metadataType.value, outData, outDataSize);
    }
    return AIMAPPER_ERROR_UNSUPPORTED;
}

int32_t GbmMesaMapperV5::getStandardMetadata(buffer_handle_t _Nonnull bufferHandle,
                                                 int64_t standardType, void* _Nonnull outData,
                                                 size_t outDataSize) {
    REQUIRE_DRIVER()
    VALIDATE_BUFFER_HANDLE(bufferHandle)

    gralloc_handle_t* handle = gralloc_handle(bufferHandle);
    if (!handle) {
        log_e("Failed to get gralloc handle");
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    auto provider = [&]<StandardMetadataType T>(auto&& provide) -> int32_t {
        return getStandardMetadata(bufferHandle, provide, StandardMetadata<T>{});
    };
    
    return provideStandardMetadata(static_cast<StandardMetadataType>(standardType), 
                                  outData, outDataSize, provider);
}

template <typename F, StandardMetadataType metadataType>
int32_t GbmMesaMapperV5::getStandardMetadata(buffer_handle_t handle, F&& provide,
                                                 StandardMetadata<metadataType>) {
    gralloc_handle_t *hnd = gralloc_handle(handle);
    gralloc_metadata_t *metadata = nullptr;

    if (!hnd) return AIMAPPER_ERROR_BAD_BUFFER;
    
    createMetadata(hnd, &metadata);
    if (!metadata) return AIMAPPER_ERROR_NO_RESOURCES;

    if constexpr (metadataType == StandardMetadataType::BUFFER_ID) {
        return provide(reinterpret_cast<uint64_t>(handle));
    }
    if constexpr (metadataType == StandardMetadataType::WIDTH) {
        return provide(static_cast<int32_t>(hnd->width));
    }
    if constexpr (metadataType == StandardMetadataType::HEIGHT) {
        return provide(static_cast<int32_t>(hnd->height));
    }
    if constexpr (metadataType == StandardMetadataType::LAYER_COUNT) {
        return provide(1);
    }
    if constexpr (metadataType == StandardMetadataType::PIXEL_FORMAT_REQUESTED) {
        return provide(static_cast<PixelFormat>(hnd->format));
    }
    if constexpr (metadataType == StandardMetadataType::PIXEL_FORMAT_FOURCC) {
        auto forcc_format = static_cast<uint32_t>(gralloc_gm_android_format_to_gbm_format(hnd->format));
        if (forcc_format > 0)
            return provide(forcc_format);
        return AIMAPPER_ERROR_UNSUPPORTED;
    }
    if constexpr (metadataType == StandardMetadataType::PIXEL_FORMAT_MODIFIER) {
        return provide(hnd->modifier);
    }
    if constexpr (metadataType == StandardMetadataType::USAGE) {
        return provide(static_cast<BufferUsage>(hnd->usage));
    }
    if constexpr (metadataType == StandardMetadataType::ALLOCATION_SIZE) {
        size_t size = 0;
        struct gbm_bo* bo = gralloc_get_gbm_bo_from_handle(handle);
        if (bo) size = gbm_bo_get_stride(bo) * gbm_bo_get_height(bo);
        return provide(static_cast<uint64_t>(size));
    }
    if constexpr (metadataType == StandardMetadataType::PROTECTED_CONTENT) {
        uint64_t hasProtectedContent =
                (hnd->usage & static_cast<int64_t>(BufferUsage::PROTECTED)) ? 1 : 0;
        return provide(hasProtectedContent);
    }
    if constexpr (metadataType == StandardMetadataType::COMPRESSION) {
        return provide(android::gralloc4::Compression_None);
    }
    if constexpr (metadataType == StandardMetadataType::INTERLACED) {
        return provide(android::gralloc4::Interlaced_None);
    }
    if constexpr (metadataType == StandardMetadataType::CHROMA_SITING) {
        return provide(android::gralloc4::ChromaSiting_None);
    }
    if constexpr (metadataType == StandardMetadataType::PLANE_LAYOUTS) {
        std::vector<PlaneLayout> planeLayouts;
        getPlaneLayouts(gralloc_gm_android_format_to_gbm_format(hnd->format), &planeLayouts);

        for (size_t plane = 0; plane < planeLayouts.size(); plane++) {
            PlaneLayout& planeLayout = planeLayouts[plane];
            planeLayout.offsetInBytes = 0;
            planeLayout.strideInBytes = hnd->stride;
            // FIXME: vertical_subsampling=1 for now
            planeLayout.totalSizeInBytes = hnd->stride * DIV_ROUND_UP(hnd->height, 1);
            planeLayout.widthInSamples =
                    hnd->width / planeLayout.horizontalSubsampling;
            planeLayout.heightInSamples =
                    hnd->height / planeLayout.verticalSubsampling;
        }

        return provide(planeLayouts);
    }
    if constexpr (metadataType == StandardMetadataType::CROP) {
        const uint32_t numPlanes = 1; // We only support 1 currently
        const uint32_t w = hnd->width;
        const uint32_t h = hnd->height;
        std::vector<aidl::android::hardware::graphics::common::Rect> crops;
        for (uint32_t plane = 0; plane < numPlanes; plane++) {
            aidl::android::hardware::graphics::common::Rect crop;
            crop.left = 0;
            crop.top = 0;
            crop.right = w;
            crop.bottom = h;
            crops.push_back(crop);
        }

        return provide(crops);
    }
    if constexpr (metadataType == StandardMetadataType::DATASPACE) {
        return provide(metadata->dataspace);
    }
    if constexpr (metadataType == StandardMetadataType::BLEND_MODE) {
        return provide(metadata->blend_mode);
    }
    if constexpr (metadataType == StandardMetadataType::SMPTE2086) {
        return provide(metadata->smpte2086);
    }
    if constexpr (metadataType == StandardMetadataType::CTA861_3) {
        return provide(metadata->cta861_3);
    }
    if constexpr (metadataType == StandardMetadataType::STRIDE) {
        // This stride should be the same value of AllocationResult of Allocator.
        // This stride will be used in validateBufferSize(), and unit is pixels.
        return provide(static_cast<int32_t>(gralloc_gm_android_caculate_pixel_stride(hnd->format, hnd->stride)));
    }
    if constexpr (metadataType == StandardMetadataType::NAME) {
        // Provide a descriptive name for the buffer
        std::string name = "GBM_Buffer_" + std::to_string(hnd->prime_fd) + 
                          "_" + std::to_string(hnd->width) + "x" + std::to_string(hnd->height);
        return provide(name);
    }

    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error GbmMesaMapperV5::setMetadata(const native_handle_t* buffer,
                                            AIMapper_MetadataType metadataType,
                                            const void* _Nonnull metadata,
                                            size_t metadataSize) {
    if (!isStandardMetadata(metadataType)) {
        return AIMAPPER_ERROR_UNSUPPORTED; // It is acceptable to non-standard metadata type.
    }

    buffer_handle_t bufferHandle = reinterpret_cast<buffer_handle_t>(buffer);
    return setStandardMetadata(bufferHandle, metadataType.value, metadata, metadataSize);
}

AIMapper_Error GbmMesaMapperV5::setStandardMetadata(buffer_handle_t _Nonnull buffer,
                                                    int64_t standardMetadataType,
                                                    const void* _Nonnull metadata,
                                                    size_t metadataSize) {
    REQUIRE_DRIVER()
    VALIDATE_BUFFER_HANDLE(buffer)

    gralloc_handle_t* handle = gralloc_handle(buffer);
    if (!handle) {
        log_e("Failed to get gralloc handle");
        return AIMAPPER_ERROR_BAD_BUFFER;
    }

    gralloc_metadata_t* grallocMetadata = nullptr;
    if (createMetadata(handle, &grallocMetadata) != 0 || !grallocMetadata) {
        log_e("Failed to create or retrieve metadata for buffer (fd=%d)", handle->prime_fd);
        return AIMAPPER_ERROR_NO_RESOURCES;
    }

    StandardMetadataType metadataTypeEnum = static_cast<StandardMetadataType>(standardMetadataType);
    std::string metadataTypeName = toString(metadataTypeEnum);
    log_v("Setting metadata type: %s (%ld), size: %zu", metadataTypeName.c_str(), standardMetadataType, metadataSize);

    switch (metadataTypeEnum) {
        case StandardMetadataType::DATASPACE: {
            if (metadataSize != sizeof(Dataspace)) return AIMAPPER_ERROR_BAD_VALUE;
            const auto* value = static_cast<const Dataspace*>(metadata);
            grallocMetadata->dataspace = *value;
            log_d("Set dataspace to %d for handle (fd = %d)", static_cast<int>(*value), handle->prime_fd);
            return AIMAPPER_ERROR_NONE;
        }
        case StandardMetadataType::BLEND_MODE: {
            if (metadataSize != sizeof(BlendMode)) return AIMAPPER_ERROR_BAD_VALUE;
            const auto* value = static_cast<const BlendMode*>(metadata);
            grallocMetadata->blend_mode = *value;
            log_d("Set blend_mode to %d for handle (fd = %d)", static_cast<int>(*value), handle->prime_fd);
            return AIMAPPER_ERROR_NONE;
        }
        case StandardMetadataType::SMPTE2086: {
            if (metadataSize != sizeof(Smpte2086)) return AIMAPPER_ERROR_BAD_VALUE;
            const auto* value = static_cast<const Smpte2086*>(metadata);
            grallocMetadata->smpte2086 = *value;
            return AIMAPPER_ERROR_NONE;
        }
        case StandardMetadataType::CTA861_3: {
            if (metadataSize != sizeof(Cta861_3)) return AIMAPPER_ERROR_BAD_VALUE;
            const auto* value = static_cast<const Cta861_3*>(metadata);
            grallocMetadata->cta861_3 = *value;
            return AIMAPPER_ERROR_NONE;
        }

        // Read-Only types
        case StandardMetadataType::BUFFER_ID:
        case StandardMetadataType::NAME:
        case StandardMetadataType::WIDTH:
        case StandardMetadataType::HEIGHT:
        case StandardMetadataType::LAYER_COUNT:
        case StandardMetadataType::PIXEL_FORMAT_REQUESTED:
        case StandardMetadataType::USAGE:
            log_w("Metadata type %s is read-only", metadataTypeName.c_str());
            return AIMAPPER_ERROR_BAD_VALUE;

        default:
            log_i("Metadata type %s is not supported for set", metadataTypeName.c_str());
            return AIMAPPER_ERROR_UNSUPPORTED;
    }
}

constexpr AIMapper_MetadataTypeDescription describeStandard(StandardMetadataType type,
                                                            bool isGettable, bool isSettable) {
    return {{STANDARD_METADATA_NAME, static_cast<int64_t>(type)},
            nullptr,
            isGettable,
            isSettable,
            {0}};
}

AIMapper_Error GbmMesaMapperV5::listSupportedMetadataTypes(
        const AIMapper_MetadataTypeDescription* _Nullable* _Nonnull outDescriptionList,
        size_t* _Nonnull outNumberOfDescriptions) {
    static constexpr std::array<AIMapper_MetadataTypeDescription, 21> sSupportedMetadataTypes{
        describeStandard(StandardMetadataType::BUFFER_ID, true, false),
        describeStandard(StandardMetadataType::NAME, true, false),
        describeStandard(StandardMetadataType::WIDTH, true, false),
        describeStandard(StandardMetadataType::HEIGHT, true, false),
        describeStandard(StandardMetadataType::LAYER_COUNT, true, false),
        describeStandard(StandardMetadataType::PIXEL_FORMAT_REQUESTED, true, false),
        describeStandard(StandardMetadataType::PIXEL_FORMAT_FOURCC, true, false),
        describeStandard(StandardMetadataType::PIXEL_FORMAT_MODIFIER, true, false),
        describeStandard(StandardMetadataType::USAGE, true, false),
        describeStandard(StandardMetadataType::ALLOCATION_SIZE, true, false),
        describeStandard(StandardMetadataType::PROTECTED_CONTENT, true, false),
        describeStandard(StandardMetadataType::COMPRESSION, true, false),
        describeStandard(StandardMetadataType::INTERLACED, true, false),
        describeStandard(StandardMetadataType::CHROMA_SITING, true, false),
        describeStandard(StandardMetadataType::PLANE_LAYOUTS, true, false),
        describeStandard(StandardMetadataType::CROP, true, false),
        describeStandard(StandardMetadataType::DATASPACE, true, true),
        describeStandard(StandardMetadataType::BLEND_MODE, true, true),
        describeStandard(StandardMetadataType::SMPTE2086, true, true),
        describeStandard(StandardMetadataType::CTA861_3, true, true),
        describeStandard(StandardMetadataType::STRIDE, true, false)
    };
    *outDescriptionList = sSupportedMetadataTypes.data();
    *outNumberOfDescriptions = sSupportedMetadataTypes.size();
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::dumpBuffer(
        buffer_handle_t _Nonnull bufferHandle,
        AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback, void* context) {
    VALIDATE_DRIVER_AND_BUFFER_HANDLE(bufferHandle)
    
    auto callback = [&](AIMapper_MetadataType type, const std::vector<uint8_t>& buffer) {
        dumpBufferCallback(context, type, buffer.data(), buffer.size());
    };
    
    dumpBuffer(bufferHandle, callback);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::dumpAllBuffers(
        AIMapper_BeginDumpBufferCallback _Nonnull beginDumpBufferCallback,
        AIMapper_DumpBufferCallback _Nonnull dumpBufferCallback, void* context) {
    REQUIRE_DRIVER()
    
    auto callback = [&](AIMapper_MetadataType type, const std::vector<uint8_t>& buffer) {
        dumpBufferCallback(context, type, buffer.data(), buffer.size());
    };

    // Thread-safe iteration through all metadata to find active buffers
    std::vector<int> activeFds;
    {
        std::lock_guard<std::mutex> lock(gralloc_metadata_mutex);
        for (const auto& pair : gralloc_metadata_prime_fd_map) {
            gralloc_metadata_t* metadata = pair.second;
            if (metadata && metadata->prime_fd >= 0) {
                activeFds.push_back(metadata->prime_fd);
            }
        }
    }

    log_i("Dumping %zu active buffers", activeFds.size());
    for (int fd : activeFds) {
        // Create a dummy handle for the callback
        // Note: This is a workaround since we don't store actual handles
        beginDumpBufferCallback(context, reinterpret_cast<buffer_handle_t>(static_cast<uintptr_t>(fd)));
        log_d("Dumped buffer metadata for fd=%d", fd);
    }

    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error GbmMesaMapperV5::getReservedRegion(buffer_handle_t _Nonnull buffer,
                                                      void* _Nullable* _Nonnull outReservedRegion,
                                                      uint64_t* _Nonnull outReservedSize) {
    VALIDATE_DRIVER_AND_BUFFER_HANDLE(buffer)
    *outReservedRegion = nullptr;
    *outReservedSize = 0;
    return AIMAPPER_ERROR_NONE; // Not supported
}

extern "C" uint32_t ANDROID_HAL_MAPPER_VERSION = AIMAPPER_VERSION_5;

extern "C" AIMapper_Error AIMapper_loadIMapper(AIMapper* _Nullable* _Nonnull outImplementation) {
    static vendor::mapper::IMapperProvider<GbmMesaMapperV5> provider;
    return provider.load(outImplementation);
}

const std::unordered_map<uint32_t, std::vector<PlaneLayout>>& GetPlaneLayoutsMap() {
    static const auto* kPlaneLayoutsMap =
            new std::unordered_map<uint32_t, std::vector<PlaneLayout>>({
                    {GBM_FORMAT_ABGR8888,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 8,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 16,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_A,
                                             .offsetInBits = 24,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 32,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_ABGR2101010,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 10},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 10,
                                             .sizeInBits = 10},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 20,
                                             .sizeInBits = 10},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_A,
                                             .offsetInBits = 30,
                                             .sizeInBits = 2}},
                             .sampleIncrementInBits = 32,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_ABGR16161616F,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 16},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 16,
                                             .sizeInBits = 16},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 32,
                                             .sizeInBits = 16},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_A,
                                             .offsetInBits = 48,
                                             .sizeInBits = 16}},
                             .sampleIncrementInBits = 64,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_ARGB8888,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 8,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 16,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_A,
                                             .offsetInBits = 24,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 32,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_NV12,
                     {{
                              .components = {{.type = android::gralloc4::PlaneLayoutComponentType_Y,
                                              .offsetInBits = 0,
                                              .sizeInBits = 8}},
                              .sampleIncrementInBits = 8,
                              .horizontalSubsampling = 1,
                              .verticalSubsampling = 1,
                      },
                      {
                              .components =
                                      {{.type = android::gralloc4::PlaneLayoutComponentType_CB,
                                        .offsetInBits = 0,
                                        .sizeInBits = 8},
                                       {.type = android::gralloc4::PlaneLayoutComponentType_CR,
                                        .offsetInBits = 8,
                                        .sizeInBits = 8}},
                              .sampleIncrementInBits = 16,
                              .horizontalSubsampling = 2,
                              .verticalSubsampling = 2,
                      }}},

                    {GBM_FORMAT_NV21,
                     {{
                              .components = {{.type = android::gralloc4::PlaneLayoutComponentType_Y,
                                              .offsetInBits = 0,
                                              .sizeInBits = 8}},
                              .sampleIncrementInBits = 8,
                              .horizontalSubsampling = 1,
                              .verticalSubsampling = 1,
                      },
                      {
                              .components =
                                      {{.type = android::gralloc4::PlaneLayoutComponentType_CR,
                                        .offsetInBits = 0,
                                        .sizeInBits = 8},
                                       {.type = android::gralloc4::PlaneLayoutComponentType_CB,
                                        .offsetInBits = 8,
                                        .sizeInBits = 8}},
                              .sampleIncrementInBits = 16,
                              .horizontalSubsampling = 2,
                              .verticalSubsampling = 2,
                      }}},

                    {GBM_FORMAT_R8,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 8,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_R16,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 16}},
                             .sampleIncrementInBits = 16,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_RGB565,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 0,
                                             .sizeInBits = 5},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 5,
                                             .sizeInBits = 6},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 11,
                                             .sizeInBits = 5}},
                             .sampleIncrementInBits = 16,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_BGR888,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 8,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 16,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 24,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_XBGR8888,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 8,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 16,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 32,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_YVU420,
                     {
                             {
                                     .components = {{.type = android::gralloc4::
                                                             PlaneLayoutComponentType_Y,
                                                     .offsetInBits = 0,
                                                     .sizeInBits = 8}},
                                     .sampleIncrementInBits = 8,
                                     .horizontalSubsampling = 1,
                                     .verticalSubsampling = 1,
                             },
                             {
                                     .components = {{.type = android::gralloc4::
                                                             PlaneLayoutComponentType_CR,
                                                     .offsetInBits = 0,
                                                     .sizeInBits = 8}},
                                     .sampleIncrementInBits = 8,
                                     .horizontalSubsampling = 2,
                                     .verticalSubsampling = 2,
                             },
                             {
                                     .components = {{.type = android::gralloc4::
                                                             PlaneLayoutComponentType_CB,
                                                     .offsetInBits = 0,
                                                     .sizeInBits = 8}},
                                     .sampleIncrementInBits = 8,
                                     .horizontalSubsampling = 2,
                                     .verticalSubsampling = 2,
                             },
                     }},

                    {GBM_FORMAT_RGBX8888,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 16,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 8,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 32,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    {GBM_FORMAT_XRGB8888,
                     {{
                             .components = {{.type = android::gralloc4::PlaneLayoutComponentType_B,
                                             .offsetInBits = 16,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_G,
                                             .offsetInBits = 8,
                                             .sizeInBits = 8},
                                            {.type = android::gralloc4::PlaneLayoutComponentType_R,
                                             .offsetInBits = 0,
                                             .sizeInBits = 8}},
                             .sampleIncrementInBits = 32,
                             .horizontalSubsampling = 1,
                             .verticalSubsampling = 1,
                     }}},

                    // TODO: Add support for more pixel format.
            });
    return *kPlaneLayoutsMap;
}

int getPlaneLayouts(uint32_t gbmFormat, std::vector<PlaneLayout>* outPlaneLayouts) {
    const auto& planeLayoutsMap = GetPlaneLayoutsMap();
    const auto it = planeLayoutsMap.find(gbmFormat);
    if (it == planeLayoutsMap.end()) {
        log_e("Unknown plane layout for format %d", gbmFormat);
        return -EINVAL;
    }

    *outPlaneLayouts = it->second;
    return 0;
}

#endif // GRALLOC_GBM_MESA_STABLEC_MAPPER_MAPPER_CPP_
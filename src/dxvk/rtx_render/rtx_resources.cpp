/*
* Copyright (c) 2021-2026, NVIDIA CORPORATION. All rights reserved.
*
* Permission is hereby granted, free of charge, to any person obtaining a
* copy of this software and associated documentation files (the "Software"),
* to deal in the Software without restriction, including without limitation
* the rights to use, copy, modify, merge, publish, distribute, sublicense,
* and/or sell copies of the Software, and to permit persons to whom the
* Software is furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/
#include <random>
#include "rtx_resources.h"
#include "dxvk_device.h"
#include "dxvk_context.h"
#include "dxvk_memory_diagnostics.h"
#include "../imgui/dxvk_imgui.h"
#include "../util/util_blueNoise_128x128x64.h"
#include <rtxdi/RtxdiParameters.h>
#include "rtx/pass/raytrace_args.h"
#include "rtx/pass/gbuffer/gbuffer_binding_indices.h"
#include "rtx/pass/integrate/integrate_indirect_binding_indices.h"
#include "rtx/algorithm/nee_cache_data.h"
#include "rtx/utility/procedural_noise.h"
#include <assert.h>
#include "rtx_options.h"
#include "rtx/utility/gpu_printing.h"
#include "rtx_terrain_baker.h"
#include "rtx_scene_manager.h"
#include "rtx_texture_manager.h"
#include "rtx_debug_view.h"
#include "rtx_xess.h"
#include "rtx_sparse_rendering.h"
#include "rtx_restir_gi_rayquery.h"
#include "rtx_ray_reconstruction.h"
#include "rtx_rtxdi_rayquery.h"
#include "../util/util_global_time.h"

namespace dxvk {

#ifdef REMIX_DEVELOPMENT
  std::unordered_map<const DxvkImageView*, std::string> Resources::s_resourcesViewMap;
  std::unordered_set<const DxvkImageView*> Resources::s_dynamicAliasingResourcesSet;
  bool Resources::s_queryAliasing = false;
  std::string Resources::s_resourceAliasingQueryText;
  bool Resources::s_startAliasingAnalyzer = false;
  std::string Resources::s_aliasingAnalyzerResultText;
#endif

  Rc<DxvkImageView> Resources::createImageView(Rc<DxvkContext>& ctx,
                                               const Rc<DxvkImage>& image,
                                               const VkFormat format,
                                               const uint32_t numLayers,
                                               const VkImageViewType imageViewType,
                                               const VkImageUsageFlags extraUsageFlags,
                                               const uint32_t mipLevels) {
    DxvkImageViewCreateInfo viewInfo;
    viewInfo.type = imageViewType;
    viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | extraUsageFlags;
    viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.minLevel = 0;
    viewInfo.numLevels = mipLevels;
    viewInfo.minLayer = 0;
    viewInfo.numLayers = numLayers;

    viewInfo.format = format;

    return ctx->getDevice()->createImageView(image, viewInfo);
  }

  Resources::Resource Resources::createImageResource(Rc<DxvkContext>& ctx,
                                                     const char* name,
                                                     const VkExtent3D& extent,
                                                     const VkFormat format,
                                                     const uint32_t numLayers,
                                                     const VkImageType imageType,
                                                     const VkImageViewType imageViewType,
                                                     const VkImageCreateFlags imageCreateFlags,
                                                     const VkImageUsageFlags extraUsageFlags,
                                                     const VkClearColorValue clearValue,
                                                     const uint32_t mipLevels) {
    assert (mipLevels > 0);
    // max mip levels a texture can have based on its size:
    assert (mipLevels <= static_cast<uint32_t>(std::floor(std::log2(std::max(extent.width, extent.height)))) + 1);

    DxvkImageCreateInfo desc;
    desc.type = imageType;
    desc.flags = imageCreateFlags;
    desc.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    desc.extent = extent;
    desc.numLayers = numLayers;
    desc.mipLevels = mipLevels; 
    desc.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | extraUsageFlags;
    desc.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    desc.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    desc.tiling = VK_IMAGE_TILING_OPTIMAL;
    desc.layout = VK_IMAGE_LAYOUT_UNDEFINED;

    desc.format = format;

    if (imageViewType == VK_IMAGE_VIEW_TYPE_CUBE) {
      desc.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }

    Resource resource;
    resource.image = ctx->getDevice()->createImage(desc, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXRenderTarget, name);
    resource.view = createImageView(ctx, resource.image, format, numLayers, imageViewType, extraUsageFlags, mipLevels);
    ctx->changeImageLayout(resource.image, VK_IMAGE_LAYOUT_GENERAL);

    VkImageSubresourceRange subRange = {};
    subRange.layerCount = 1;
    subRange.levelCount = 1;
    subRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    // Note: Initialize to zero, or we get corruption on resolution change
    ctx->clearColorImage(resource.image, clearValue, subRange);

#ifdef REMIX_DEVELOPMENT
    if (s_resourcesViewMap.find(resource.view.ptr()) == s_resourcesViewMap.end()) {
      s_resourcesViewMap[resource.view.ptr()] = std::string(name);
    }
#endif

    return resource;
  }

  Resources::Resource Resources::createObjectPickingImage(Rc<DxvkContext>& ctx, const VkExtent3D& extent) {
    return createImageResource(ctx, "primary object picking", extent, VK_FORMAT_R32_UINT);
  }

  Resources::SharedResource::SharedResource(Resources::Resource&& _resource)
    : resource(std::move(_resource)) {
  }

  Resources::SharedResource::SharedResource(Rc<DxvkBuffer>&& _buffer)
    : buffer(std::move(_buffer)) {
  }

  Resources::AliasedResource::AliasedResource(Rc<DxvkContext>& ctx,
                                              const VkExtent3D& extent,
                                              const VkFormat format,
                                              const char* name,
                                              const bool allowCompatibleFormatAliasing,
                                              const uint32_t numLayers,
                                              const VkImageType imageType,
                                              const VkImageViewType imageViewType,
                                              VkImageCreateFlags imageCreateFlags,
                                              const VkImageUsageFlags extraUsageFlags,
                                              const VkClearColorValue clearValue,
                                              const uint32_t mipLevels)
#ifdef REMIX_DEVELOPMENT
    : m_thisObjectAddress(std::make_shared<const Resources::AliasedResource*>(this))
    , m_name(name)
#endif
  {

    if (allowCompatibleFormatAliasing) {
      imageCreateFlags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    m_device = ctx->getDevice().ptr();
    m_sharedResource = new SharedResource(createImageResource(ctx, name, extent, format, numLayers, imageType, imageViewType, 
                                                              imageCreateFlags, extraUsageFlags, clearValue, mipLevels));
    m_view = m_sharedResource->resource.view;
    
    // Register that we are the owner, since the createImageResource call will perform a surface clear with `clearValue`.
    registerAccess(AccessType::Write);

#ifdef REMIX_DEVELOPMENT
    if (s_resourcesViewMap.find(m_view.ptr()) == s_resourcesViewMap.end()) {
      s_resourcesViewMap[m_view.ptr()] = std::string(name);
    }
#endif
  }

  Resources::AliasedResource::AliasedResource(const Resources::AliasedResource& other,
                                              Rc<DxvkContext>& ctx,
                                              const VkExtent3D& extent,
                                              const VkFormat format,
                                              const char* name,
                                              const uint32_t numLayers,
                                              const VkImageType imageType,
                                              const VkImageViewType imageViewType)
    : m_device(other.m_device)
    , m_sharedResource(other.m_sharedResource)
#ifdef REMIX_DEVELOPMENT
    , m_thisObjectAddress(std::make_shared<const Resources::AliasedResource*>(this))
    , m_name(name)
#endif
  {
    const DxvkImageCreateInfo& otherImageInfo = other.imageInfo();

#ifdef REMIX_DEVELOPMENT
    const bool areFormatsCompatibleResult =
      format == otherImageInfo.format ||
      ((otherImageInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
       areFormatsCompatible(format, otherImageInfo.format));

    assert(
      extent.width == otherImageInfo.extent.width &&
      extent.height == otherImageInfo.extent.height &&
      extent.depth == otherImageInfo.extent.depth &&
      numLayers == otherImageInfo.numLayers &&
      imageType == otherImageInfo.type &&
      imageViewType == other.imageViewType() &&
      areFormatsCompatibleResult &&
      "Input aliased resource was created with incompatible create resource parameters");
#endif

    if (format == otherImageInfo.format) {
      m_view = other.m_view;
    } else {
      m_view = createImageView(ctx, m_sharedResource->resource.image, format, numLayers, imageViewType);
    }

#ifdef REMIX_DEVELOPMENT
    if (s_resourcesViewMap.find(m_view.ptr()) == s_resourcesViewMap.end()) {
      s_resourcesViewMap[m_view.ptr()] = std::string(name);
    }
#endif
  }

  Resources::AliasedResource::AliasedResource(const Resources::AliasedResource& other, const char* name)
    : m_device(other.m_device)
    , m_sharedResource(other.m_sharedResource)
    , m_view(other.m_view)
#ifdef REMIX_DEVELOPMENT
    , m_thisObjectAddress(std::make_shared<const Resources::AliasedResource*>(this))
    , m_name(name)
#endif
  {
  }

  Resources::AliasedResource::AliasedResource(DxvkDevice* device, Rc<DxvkBuffer>&& buffer, const char* name)
    : m_device(device)
    , m_sharedResource(new SharedResource(std::move(buffer)))
#ifdef REMIX_DEVELOPMENT
    , m_thisObjectAddress(std::make_shared<const Resources::AliasedResource*>(this))
    , m_name(name)
#endif
  {
    // A new buffer's contents are undefined, so its first handle is taken to have written it.
    registerAccess(AccessType::Write);
  }

  Resources::AliasedResource& Resources::AliasedResource::operator=(Resources::AliasedResource&& other) {
    if (this != &other) {
      m_device = other.m_device;
      const bool takeOwnershipAfterMove = other.ownsResource();
      m_sharedResource = std::move(other.m_sharedResource);
#ifdef REMIX_DEVELOPMENT
      s_resourcesViewMap.erase(m_view.ptr());
#endif
      m_view = other.m_view;
      m_writeFrameIdx = other.m_writeFrameIdx;
#ifdef REMIX_DEVELOPMENT
      m_thisObjectAddress = std::make_shared<const AliasedResource*>(this);
      m_name = other.m_name;
      if (takeOwnershipAfterMove) {
        takeOwnership();
      }
#endif
    }

    return *this;
  }

  Rc<DxvkImageView> Resources::AliasedResource::view(Resources::AccessType accessType, bool isAccessedByGPU) const {
    registerAccess(accessType, isAccessedByGPU);

    return m_view;
  }

  Rc<DxvkImage> Resources::AliasedResource::image(Resources::AccessType accessType, bool isAccessedByGPU) const {
    registerAccess(accessType, isAccessedByGPU);

    return m_sharedResource->resource.image;
  }

  const Resources::Resource& Resources::AliasedResource::resource(Resources::AccessType accessType, bool isAccessedByGPU) const {
    registerAccess(accessType, isAccessedByGPU);

    m_sharedResource->resource.view = m_view;

    return m_sharedResource->resource;
  }

  bool Resources::AliasedResource::ownsResource() const {
#ifdef REMIX_DEVELOPMENT
    return !m_sharedResource->owner.expired() && m_sharedResource->owner.lock() == m_thisObjectAddress;
#else
    return true;
#endif
  }

  void Resources::AliasedResource::reset() {
    m_sharedResource = nullptr;
#ifdef REMIX_DEVELOPMENT
    s_resourcesViewMap.erase(m_view.ptr());
#endif
    m_view = nullptr;
#ifdef REMIX_DEVELOPMENT
    m_thisObjectAddress = nullptr;
#endif
  }

  const char* Resources::AliasedResource::name() const {
#ifdef REMIX_DEVELOPMENT     
    return m_name;
#else
    return nullptr;
#endif
  }

  void Resources::AliasedResource::registerAccess(AccessType accessType, bool isAccessedByGPU) const {

    if (isAccessedByGPU) {
      switch (accessType) {
      case AccessType::Write:
      case AccessType::ReadWrite:
        m_writeFrameIdx = m_device->getCurrentFrameId();
        break;
      case AccessType::Read:
        // Do nothing
        break;
      default:
        assert(0 && "Unsupported access type");
        break;
      }
    }

#ifdef REMIX_DEVELOPMENT   
    if (isAccessedByGPU) {
      switch (accessType) {
      case AccessType::Write:
        takeOwnership();
        break;
      case AccessType::ReadWrite:
      case AccessType::Read:
        if (!ownsResource()) {
          std::string errorMessage = str::format("AliasedResource WAR hazard detected:",
                 "\nNew access type: ", accessType == AccessType::Read ? "Read" : "ReadWrite",
                 "\nNew owner: \"", name() ? name() : "name unknown", "\""
                 "\nPrevious owner: \"", m_sharedResource->owner.expired()
                                       ? "not set"
                                       : (*m_sharedResource->owner.lock().get())->name()
                                          ? (*m_sharedResource->owner.lock().get())->name()
                                          : "name unknown", "\"");
          ONCE(Logger::err(errorMessage));
          assert(0 && "[AliasedResource] WAR hazard detected");
        }
        break;
      default:
        assert(0 && "Unsupported access type");
        break;
      }
    }
#endif
  }

  void Resources::AliasedResource::takeOwnership() const {
#ifdef REMIX_DEVELOPMENT
    m_sharedResource->owner = m_thisObjectAddress;
#endif
  }

  bool Resources::AliasedResource::sharesTheSameView(const Resources::AliasedResource& other) const {
    return m_view.ptr() == other.m_view.ptr();
  }

  Resources::AliasedBuffer::AliasedBuffer(DxvkDevice* device, Rc<DxvkBuffer>&& buffer, const char* name)
    : AliasedResource(device, std::move(buffer), name) {
  }

  Resources::AliasedBuffer::AliasedBuffer(const AliasedBuffer& other, const char* name)
    : AliasedResource(other, name) {
  }

  DxvkBufferSlice Resources::AliasedBuffer::slice(AccessType accessType, bool isAccessedByGPU) const {
    registerAccess(accessType, isAccessedByGPU);

    return DxvkBufferSlice(sharedBuffer(), 0, sharedBuffer()->info().size);
  }

  Resources::Resources(DxvkDevice* device)
    : CommonDeviceObject(device) { }

  bool Resources::validateRaytracingOutput(const VkExtent3D& downscaledExtent, const VkExtent3D& targetExtent) const {
    if (!m_raytracingOutput.isReady() || m_targetExtent != targetExtent || m_downscaledExtent != downscaledExtent) {
      return false;
    }

    return areDownscaledResourcesCurrent();
  }

  // Whether the option-dependent parts of the downscaled allocation still match the options, which can change without a resize.
  bool Resources::areDownscaledResourcesCurrent() const {
    const SparseRendering::CompactedStorageLayout compactedStorage =
      device()->getCommon()->metaSparseRendering().calculateCompactedStorageLayout(m_downscaledExtent);

    return compactedStorage.capacity == m_compactedStorageCapacity &&
           compactedStorage.squaresPerRow == m_compactedStorageSquaresPerRow &&
           needsDisocclusionMaskForRR(compactedStorage.capacity) == m_disocclusionMaskForRRAllocated &&
           needsRtxdiGradientResources() == m_rtxdiGradientResourcesAllocated &&
           needsRtxdiIlluminanceResources() == m_rtxdiIlluminanceResourcesAllocated;
  }

  bool Resources::needsRtxdiGradientResources() const {
    if (!RtxOptions::useRTXDI() || !DxvkRtxdiRayQuery::enableDenoiserGradient()) {
      return false;
    }

    const bool restirGIValidatesLighting = RtxOptions::useReSTIRGI() && DxvkReSTIRGIRayQuery::validateLightingChange();
    return needsNrdDenoisingGuideResources() || restirGIValidatesLighting;
  }

  // Best-light sampling ranks lights by the current illuminance, so it needs the pair even without gradients.
  bool Resources::needsRtxdiIlluminanceResources() const {
    if (!RtxOptions::useRTXDI()) {
      return false;
    }

    return needsRtxdiGradientResources() || DxvkRtxdiRayQuery::enableBestLightSampling();
  }

  // Ray Reconstruction reads the mask only when it is blurred.
  // When it is not blurred, the compacted GBuffer leaves the mask out, and the surface index it would share stays compacted.
  bool Resources::needsDisocclusionMaskForRR(const uint32_t compactedStorageCapacity) const {
    return compactedStorageCapacity == 0 || DxvkRayReconstruction::enableDisocclusionMaskBlur();
  }

  bool Resources::needsNrdDenoisingGuideResources() const {
    return !device()->getCommon()->metaRayReconstruction().useRayReconstruction() &&
           RtxOptions::useDenoiser() &&
           !RtxOptions::useDenoiserReferenceMode();
  }

  bool Resources::needsPrimaryDenoisingNormal() const {
    return needsNrdDenoisingGuideResources() || m_rtxdiGradientResourcesAllocated;
  }

  // In-flight frame generation holds its own references, so the entries can be dropped immediately.
  // Toggling frame generation reallocates only the queues rather than every render resolution resource.
  void Resources::createDlfgResourceQueues(Rc<DxvkContext>& ctx) {
    const bool queueIsNeeded = ctx->isDLFGEnabled();
    ResourceQueue& motionVectorQueue = m_raytracingOutput.m_dlfgScreenSpaceMotionVectorQueue;
    ResourceQueue& depthQueue = m_raytracingOutput.m_dlfgDepthQueue;
    const Resource& firstDepth = depthQueue[0];
    const bool isCurrent = queueIsNeeded
      ? firstDepth.isValid() && firstDepth.image->info().extent == m_downscaledExtent
      : !firstDepth.isValid();

    if (isCurrent) {
      return;
    }

    // Pixels that are never written read as a ray miss, so that frame generation does not interpolate garbage.
    const VkClearColorValue missDepth = { ctx->getCommonObjects()->getSceneManager().getGlobals().clearColorDepth, 0.0f, 0.0f, 0.0f };

    for (uint32_t queueIndex = 0; queueIndex < kDLFGMaxGPUFramesInFlight; ++queueIndex) {
      Resource& motionVector = motionVectorQueue[queueIndex];
      Resource& depth = depthQueue[queueIndex];

      if (queueIsNeeded) {
        motionVector = createImageResource(ctx, std::string("dlfg screen space motion vector " + std::to_string(queueIndex)).c_str(), m_downscaledExtent, VK_FORMAT_R16G16_SFLOAT);
        depth = createImageResource(ctx, std::string("dlfg depth " + std::to_string(queueIndex)).c_str(), m_downscaledExtent, VK_FORMAT_R32_SFLOAT,
                                    1, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 0, VK_IMAGE_USAGE_STORAGE_BIT, missDepth);
      } else {
        motionVector.reset();
        depth.reset();
      }
    }

    motionVectorQueue.rewind();
    depthQueue.rewind();
  }

  // Tracks the denoiser per frame, so guide-only changes skip a full rebuild; flipping the RTXDI gradient or illuminance requirement still rebuilds.
  void Resources::createNrdDenoisingGuideResources(Rc<DxvkContext>& ctx) {
    const bool resourcesAreNeeded = needsNrdDenoisingGuideResources();

    const bool primaryNormalIsNeeded = needsPrimaryDenoisingNormal();

    if (primaryNormalIsNeeded != m_primaryDenoisingNormalAllocated) {
      if (primaryNormalIsNeeded) {
        m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "primary virtual world shading normal perceptual roughness denoising", true);
      } else {
        m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.reset();
      }

      // Re-aliased in onFrameBegin, so it never holds on to a host that was freed.
      m_raytracingOutput.m_primaryRtxdiTemporalPosition.reset();
      m_primaryDenoisingNormalAllocated = primaryNormalIsNeeded;
    }

    if (resourcesAreNeeded == m_nrdDenoisingGuideResourcesAllocated) {
      return;
    }

    if (resourcesAreNeeded) {
      m_raytracingOutput.m_secondaryVirtualWorldShadingNormalPerceptualRoughnessDenoising = createImageResource(ctx, "secondary virtual world shading normal perceptual roughness denoising", m_downscaledExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    } else {
      m_raytracingOutput.m_secondaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.reset();
    }

    m_nrdDenoisingGuideResourcesAllocated = resourcesAreNeeded;
  }

  void Resources::updateDlssNeuralRenderingResources(Rc<DxvkContext>& ctx) {
    const bool resourcesAreNeeded =
      device()->getCommon()->metaDlssNeuralRendering().useDlssNeuralRendering();

    if (resourcesAreNeeded == m_dlssNeuralRenderingResourcesAllocated) {
      return;
    }

    if (resourcesAreNeeded) {
      m_raytracingOutput.m_controlMask =
        createImageResource(ctx, "DLSS-NR Control Mask texture", m_downscaledExtent, VK_FORMAT_R8G8B8A8_UNORM,
        1, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 0, 8, { 1, 1, 1, 1 });
      createNeuralRenderingOutput(ctx);
    } else {
      m_raytracingOutput.m_controlMask.reset();
      m_raytracingOutput.m_neuralRenderingOutput.reset();
    }

    m_dlssNeuralRenderingResourcesAllocated = resourcesAreNeeded;
  }

  void Resources::setAovRequests(uint32_t raw, bool coverage) {
    m_rawAovRequests = raw;
    m_coverageAovRequested = coverage;
  }

  void Resources::updateOptionalResources(Rc<DxvkContext>& ctx) {
    struct OptionalResource {
      Resource& resource;
      const char* name;
      VkFormat format;
      bool enabled;
    };
    OptionalResource resources[] = {
      { m_raytracingOutput.m_primaryWorldPositionRaw, "primary world position raw", VK_FORMAT_R32G32B32A32_SFLOAT, rawAovEnabled(kRawAovWorldPosition) },
      { m_raytracingOutput.m_primaryTexcoordsRaw, "primary texcoords raw", VK_FORMAT_R32G32B32A32_SFLOAT, rawAovEnabled(kRawAovTexcoords) },
      { m_raytracingOutput.m_primaryNormalF32, "primary normal F32", VK_FORMAT_R32G32B32A32_SFLOAT, rawAovEnabled(kRawAovNormal) },
      { m_raytracingOutput.m_primaryCoverage, "primary coverage", VK_FORMAT_R32_SFLOAT, coverageAovEnabled() },
      { m_raytracingOutput.m_viewDistanceForeground, "view distance foreground", VK_FORMAT_R32_UINT, ViewDistanceOptions::distanceMode() == ViewDistanceMode::CoherentNoiseSmoothPrimary },
    };
    const auto needsUpdate = [&](const OptionalResource& entry) {
      return entry.enabled ? !entry.resource.isValid() || entry.resource.image->info().extent != m_downscaledExtent
                           : entry.resource.isValid();
    };
    if (std::none_of(std::begin(resources), std::end(resources), needsUpdate)) {
      return;
    }

    ctx->getDevice()->waitForIdle();
    for (auto& entry : resources) {
      if (needsUpdate(entry)) {
        entry.resource = entry.enabled ? createImageResource(ctx, entry.name, m_downscaledExtent, entry.format) : Resource{};
      }
    }
  }

  void Resources::releaseOptionalResources() {
    m_raytracingOutput.m_primaryWorldPositionRaw.reset();
    m_raytracingOutput.m_primaryTexcoordsRaw.reset();
    m_raytracingOutput.m_primaryNormalF32.reset();
    m_raytracingOutput.m_primaryCoverage.reset();
    m_raytracingOutput.m_viewDistanceForeground.reset();
  }

  void Resources::onFrameBegin(
    Rc<DxvkContext> ctx,
    RtxTextureManager& textureManager,
    const SceneManager& sceneManager,
    const VkExtent3D& downscaledExtent,
    const VkExtent3D& targetExtent,
    bool resetHistory,
    bool isCameraCut) {
    updateOptionalResources(ctx);

    FrameBeginContext frameBeginCtx;
    frameBeginCtx.downscaledExtent = downscaledExtent;
    frameBeginCtx.targetExtent = targetExtent;
    frameBeginCtx.frameTimeMilliseconds = GlobalTime::get().deltaTimeMs();
    frameBeginCtx.resetHistory = resetHistory;
    frameBeginCtx.isCameraCut = isCameraCut;

    executeFrameBeginEventList(m_onFrameBegin, ctx, frameBeginCtx);

    updateDlssNeuralRenderingResources(ctx);

    if (ctx->isDLFGEnabled()) {
      const uint32_t currentFrameId = ctx->getDevice()->getCurrentFrameId();
      const Rc<RtxSemaphore>& frameEndSemaphore = ctx->getCommonObjects()->metaDLFG().getFrameEndSemaphore();

      // if we've launched N frames, wait on the current - Nth frame
      if (currentFrameId >= kDLFGMaxGPUFramesInFlight) {
        // xxxnsubtil: lots of problems when toggling the enable here and during init, leaving disabled for now
        // at worst this may cause transient corruption
        //ctx->getCommandList()->addWaitSemaphore(frameEndSemaphore->handle(), currentFrameId - kDLFGMaxGPUFramesInFlight);
      } else {
        // CPU sync when semaphore wraps around
        if (currentFrameId == 0) {
          ctx->getDevice()->waitForIdle();
          // xxxnsubtil: spec does not allow signaling back to zero, but not clear how this should be handled --- recreate the semaphore?
        }
      }
    }

    createNrdDenoisingGuideResources(ctx);

    createDlfgResourceQueues(ctx);

    // The per-frame resources use the recorded extent, so that they stay on the layout the rest of the compacted set uses.
    const VkExtent3D compactedExtent = m_compactedStorageExtent;

    // A resource with no alias host is kept across frames; constructing it allocates and clears a new image.
    auto keepOrCreate = [&](AliasedResource& resource, const VkExtent3D& extent, const VkFormat format, const char* name) {
      if (resource.empty() || resource.imageInfo().extent != extent || resource.imageInfo().format != format) {
        resource = AliasedResource(ctx, extent, format, name);
      }
    };

    // Alias resources that alias to different resources frame to frame
    // Shares the confidence texture, which is idle until RTXDI computes it, unless it was never allocated.
    if (m_rtxdiGradientResourcesAllocated) {
      m_raytracingOutput.m_secondaryConeRadius = AliasedResource(m_raytracingOutput.getCurrentRtxdiConfidence(), ctx, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "Secondary Cone Radius");
    } else {
      keepOrCreate(m_raytracingOutput.m_secondaryConeRadius, compactedExtent, VK_FORMAT_R16_SFLOAT, "Secondary Cone Radius");
    }
    // SHaRC update paths and primary queries read the surface PDF after direct lighting overwrites the RTXDI illuminance, so it is not shared.
    keepOrCreate(m_raytracingOutput.m_sharedIntegrationSurfacePdf, compactedExtent, VK_FORMAT_R16_SFLOAT, "Shared Integration Surface PDF");
    // Shares the confidence texture, which is idle by the time RR runs, unless it was never allocated.
    // Its host must have the same format, because NGX reads the format of the image rather than of the view.
    if (m_rtxdiGradientResourcesAllocated) {
      m_raytracingOutput.m_rayReconstructionHitDistance = AliasedResource(m_raytracingOutput.getCurrentRtxdiConfidence(), ctx, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "DLSS-RR Hit Distance");
    } else {
      keepOrCreate(m_raytracingOutput.m_rayReconstructionHitDistance, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "DLSS-RR Hit Distance");
    }
    // Shares a primary world position the GBuffer writes once the PSR passes have read this scratch back.
    m_raytracingOutput.m_gbufferPSRData[0] = AliasedResource(m_raytracingOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal(), ctx, m_downscaledExtent, VK_FORMAT_R32G32B32A32_SFLOAT, "GBuffer PSR Data 0");

    // Alias resources depends on RTX Denoising and GI Options
    // TODO: We should automatically assign available resources at run-time instead of manually figure it out.
    //       There are numerous option combinations, which makes it easy to miss some. Review this part of the code if the AliasedResource WAR hazard is triggered.
    bool isConditionalAliasingsShareSameView = true;
    static bool cachedIsRayReconstructionEnabled = RtxOptions::isRayReconstructionEnabled();
    if (RtxOptions::isRayReconstructionEnabled()) {
      // Reset aliasing for m_primaryRtxdiTemporalPosition only when the RR setting is toggled between enabled and disabled.
      // Its host goes unallocated while nothing reads either of them, see needsPrimaryDenoisingNormal.
      if (m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.empty()) {
        m_raytracingOutput.m_primaryRtxdiTemporalPosition.reset();
      } else if (cachedIsRayReconstructionEnabled != RtxOptions::isRayReconstructionEnabled() || m_raytracingOutput.m_primaryRtxdiTemporalPosition.empty()) {
        m_raytracingOutput.m_primaryRtxdiTemporalPosition = AliasedResource(m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising, ctx, m_downscaledExtent, VK_FORMAT_R32_UINT, "primary rtxdi temporal position", true);
      }

      if (RtxOptions::integrateIndirectMode() == IntegrateIndirectMode::NeuralRadianceCache && RtxOptions::captureDebugImage() == false) {
        m_raytracingOutput.m_indirectRadianceHitDistance = AliasedResource(m_raytracingOutput.m_primaryVirtualMotionVector, ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Indirect Radiance Hit Distance", true);

        // m_primaryRtxdiTemporalPosition and m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising has different format, so they have different image views
        isConditionalAliasingsShareSameView = m_raytracingOutput.m_indirectRadianceHitDistance.sharesTheSameView(m_raytracingOutput.m_primaryVirtualMotionVector);
      } else {
        // Indirect Radiance HitT can't be aliased when using ReSTIR-GI and DLSS-RR is enabled, or debug view is enabled
        m_raytracingOutput.m_indirectRadianceHitDistance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Indirect Radiance Hit Distance", true);
      }
    } else {
      // Reset aliasing for m_primaryRtxdiTemporalPosition only when the RR setting is toggled between enabled and disabled
      if (cachedIsRayReconstructionEnabled != RtxOptions::isRayReconstructionEnabled() || m_raytracingOutput.m_primaryRtxdiTemporalPosition.empty()) {
        m_raytracingOutput.m_primaryRtxdiTemporalPosition = AliasedResource(m_raytracingOutput.m_primaryDepthDLSSRR, ctx, m_downscaledExtent, VK_FORMAT_R32_UINT, "primary rtxdi temporal position", true);
      }
      // Both resources are dense, because sparse rendering requires Ray Reconstruction,
      // so nothing in this branch is compacted.
      m_raytracingOutput.m_indirectRadianceHitDistance = AliasedResource(m_raytracingOutput.m_primaryWorldShadingNormalDLSSRR, ctx, m_downscaledExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Indirect Radiance Hit Distance", true);

      isConditionalAliasingsShareSameView = m_raytracingOutput.m_indirectRadianceHitDistance.sharesTheSameView(m_raytracingOutput.m_primaryWorldShadingNormalDLSSRR);
    }
    cachedIsRayReconstructionEnabled = RtxOptions::isRayReconstructionEnabled();

    assert(
      (!m_rtxdiGradientResourcesAllocated ||
       (m_raytracingOutput.m_secondaryConeRadius.sharesTheSameView(m_raytracingOutput.getCurrentRtxdiConfidence()) &&
        m_raytracingOutput.m_rayReconstructionHitDistance.sharesTheSameView(m_raytracingOutput.getCurrentRtxdiConfidence()))) &&
      m_raytracingOutput.m_gbufferPSRData[0].sharesTheSameView(m_raytracingOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal()) &&
      isConditionalAliasingsShareSameView &&
      "New view for an aliased resource was created on the fly. Avoid doing that or ensure it has no negative side effects.");

    // Only create SSS Textures when there're SSS materials in the scene
    {
      if (sceneManager.isSssMaterialExist() || sceneManager.isThinOpaqueMaterialExist()) {
        if (!m_raytracingOutput.m_sharedSubsurfaceData.isValid() ||
            m_raytracingOutput.m_sharedSubsurfaceData.image->info().extent != compactedExtent) {
          m_raytracingOutput.m_sharedSubsurfaceData = createImageResource(ctx, "primary subsurface material buffer", compactedExtent, VK_FORMAT_R16G16_UINT);
        }
        if (!m_raytracingOutput.m_sharedSubsurfaceDiffusionProfileData.isValid() ||
            m_raytracingOutput.m_sharedSubsurfaceDiffusionProfileData.image->info().extent != compactedExtent) {
          // The single scattering is also stored in diffusion profile texture which is used in thin opaque. So we need to create this texture for thin opaque as well.
          m_raytracingOutput.m_sharedSubsurfaceDiffusionProfileData = createImageResource(ctx, "primary subsurface material diffusion profile data buffer", compactedExtent, VK_FORMAT_R32G32_UINT);
        }
      } else {
        m_raytracingOutput.m_sharedSubsurfaceData.reset();
        m_raytracingOutput.m_sharedSubsurfaceDiffusionProfileData.reset();
      }
    }

    // Alloc / free images based on RtxOption
    if (MaterialOptions::enableUvBoundsLooping()) {
      if (!m_raytracingOutput.m_sharedTextureCoordBounds.isValid() ||
          m_raytracingOutput.m_sharedTextureCoordBounds.image->info().extent != compactedExtent) {
        m_raytracingOutput.m_sharedTextureCoordBounds =
          createImageResource(ctx, "shared texture coordinate bounds", compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT);
      }
    } else {
      m_raytracingOutput.m_sharedTextureCoordBounds.reset();
    }

    if (RtxOptions::ShadowTerminator::enableOffset()) {
      for (auto& terminatorResource : m_raytracingOutput.m_sharedTerminatorFix) {
        if (!terminatorResource.isValid() || terminatorResource.image->info().extent != m_downscaledExtent) {
          terminatorResource = createImageResource(ctx, "shadow terminator fix", m_downscaledExtent, VK_FORMAT_R16_SFLOAT);
        }
        assert(terminatorResource.isValid());
        if (resetHistory && terminatorResource.isValid()) {
          VkClearColorValue clearValue = { 0.f, 0.f, 0.f, 0.f };
          VkImageSubresourceRange subRange = {};
          subRange.layerCount = 1;
          subRange.levelCount = 1;
          subRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
          ctx->clearColorImage(terminatorResource.image, clearValue, subRange);
        }
      }
    } else {
      for (auto& terminatorResource : m_raytracingOutput.m_sharedTerminatorFix) {
        terminatorResource.reset();
      }
    }
  }

  void Resources::onResize(Rc<DxvkContext> ctx, const VkExtent3D& downscaledExtent, const VkExtent3D& targetExtent) {
    ScopedCpuProfileZone();

    if (validateRaytracingOutput(downscaledExtent, targetExtent)) {
      return;
    }

    assert(targetExtent.width > 0 && targetExtent.height > 0 && targetExtent.depth > 0);

    const bool downscaledExtentChanged = m_downscaledExtent != downscaledExtent;
    const bool downscaledResourcesChanged = downscaledExtentChanged || !areDownscaledResourcesCurrent();
    const bool targetResourcesChanged = m_targetExtent != targetExtent;
    const bool objectPickingInUse = m_raytracingOutput.m_primaryObjectPicking.isValid();

    // Every old resource is freed before any new one is allocated, so the two sets never have to fit in memory together.
    // Otherwise a GPU short on memory places part of the new set in system memory, where it stays.
    // Command lists keep the resources they used alive until they are recycled, so the release waits for that first.
    // Dropping the last reference then frees each resource immediately.
    ctx->flushCommandList();
    ctx->getDevice()->waitForIdleAndReleaseResources();

    // The DLSS-NR resources depend on both resolutions, and the frame-begin update recreates them.
    m_raytracingOutput.m_neuralRenderingOutput.reset();
    m_raytracingOutput.m_controlMask.reset();
    m_dlssNeuralRenderingResourcesAllocated = false;

    if (downscaledResourcesChanged) {
      releaseDownscaledResources();
    }

    // The optional outputs depend only on the extent, so an option change keeps them.
    if (downscaledExtentChanged) {
      releaseOptionalResources();
    }

    if (targetResourcesChanged) {
      releaseTargetResources();
    }

    executeResizeReleaseEventList(m_onResizeRelease, downscaledResourcesChanged, targetResourcesChanged);

    // DXVK keeps empty memory chunks for reuse, so they are returned to the driver explicitly.
    device()->getCommon()->memoryManager().freeUnusedChunks();

    const uint32_t fallbacksBefore = countFrameBufferFallbacks();

    if (downscaledResourcesChanged) {
      m_downscaledExtent = downscaledExtent;

      createDownscaledResources(ctx);

      // The GBuffer writes object IDs only when the image exists, and API clients copy it every frame.
      if (objectPickingInUse) {
        m_raytracingOutput.m_primaryObjectPicking = createObjectPickingImage(ctx, m_downscaledExtent);
      }
    }

    if (targetResourcesChanged) {
      m_targetExtent = targetExtent;

      createTargetResources(ctx);
    }

    if (countFrameBufferFallbacks() != fallbacksBefore) {
      Logger::warn(str::format("[RTX] Frame buffers for ", targetExtent.width, "x", targetExtent.height, " (rendering at ",
        downscaledExtent.width, "x", downscaledExtent.height, ") did not fit in video memory and were placed in system memory."));
      ImGUI::showToast(
        "NOT ENOUGH VIDEO MEMORY",
        str::format("Frame buffers for ", targetExtent.width, "x", targetExtent.height, " are in RAM, not VRAM. FPS will drop severely.\n"
          "Lower resolution or DLSS quality."));
    }
  }

  uint32_t Resources::countFrameBufferFallbacks() {
    const DxvkMemoryDiagnostics& diagnostics = DxvkMemoryDiagnostics::get();
    return diagnostics.getFallbackCount(DxvkMemoryStats::Category::RTXRenderTarget)
      + diagnostics.getFallbackCount(DxvkMemoryStats::Category::RTXBuffer);
  }

  void Resources::createConstantsBuffer() {
    DxvkBufferCreateInfo info;
    info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    info.access = VK_ACCESS_TRANSFER_WRITE_BIT;
    info.size = sizeof(RaytraceArgs);
    m_constants = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Common raytracing args constant buffer");
  }

  Rc<DxvkBuffer> Resources::getConstantsBuffer() {
    if (m_constants == nullptr) {
      createConstantsBuffer();
    }
    assert(m_constants != nullptr);
    return m_constants;
  }

  void Resources::createBlueNoiseTexture(dxvk::Rc<DxvkContext> ctx) {
    DxvkImageCreateInfo desc;
    desc.type = VK_IMAGE_TYPE_2D;
    desc.format = VK_FORMAT_R8_UNORM;
    desc.flags = 0;
    desc.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    desc.extent = VkExtent3D { 128, 128, 1 };
    desc.numLayers = 64;
    desc.mipLevels = 1;
    desc.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    desc.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    desc.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    desc.tiling = VK_IMAGE_TILING_OPTIMAL;
    desc.layout = VK_IMAGE_LAYOUT_GENERAL;

    m_blueNoiseTex = m_device->createImage(desc, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXMaterialTexture, "blue noise");

    uint32_t rowPitch = desc.extent.width;
    uint32_t layerPitch = rowPitch * desc.extent.height;

    ctx->updateImage(m_blueNoiseTex,
                     VkImageSubresourceLayers { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, desc.numLayers },
                     VkOffset3D { 0, 0, 0 },
                     desc.extent,
                     (void*) &blueNoise_128x128x64[0][0], rowPitch, layerPitch);

    ctx->emitMemoryBarrier(0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           VK_ACCESS_SHADER_READ_BIT);

    DxvkImageViewCreateInfo viewInfo;
    viewInfo.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewInfo.format = m_blueNoiseTex->info().format;
    viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.minLevel = 0;
    viewInfo.numLevels = 1;
    viewInfo.minLayer = 0;
    viewInfo.numLayers = 64;
    m_blueNoiseTexView = m_device->createImageView(m_blueNoiseTex, viewInfo);
  }

  void Resources::createValueNoiseLut(dxvk::Rc<DxvkContext> ctx) {
    const uint32_t kSize = VALUE_NOISE_RESOLUTION;
    DxvkImageCreateInfo desc;
    desc.type = VK_IMAGE_TYPE_3D;
    desc.format = VK_FORMAT_R16G16B16A16_UNORM;
    desc.flags = 0;
    desc.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    desc.extent = VkExtent3D { kSize, kSize, kSize };
    desc.numLayers = 1;
    desc.mipLevels = 1;
    desc.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    desc.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    desc.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    desc.tiling = VK_IMAGE_TILING_OPTIMAL;
    desc.layout = VK_IMAGE_LAYOUT_GENERAL;

    m_valueNoiseLut = m_device->createImage(desc, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXMaterialTexture, "value noise LUT");

    uint32_t rowPitch = desc.extent.width * sizeof(uint16_t) * 4;
    uint32_t layerPitch = rowPitch * desc.extent.height;

    std::default_random_engine generator;
    std::uniform_real_distribution<float> dist(0.f, 1.f);

    std::vector<uint64_t> data(kSize * kSize * kSize);
    for (uint32_t i = 0; i < data.size(); i++) {
        uint64_t r = packUnorm<16, uint16_t>(fabs(dist(generator)));
        uint64_t g = packUnorm<16, uint16_t>(fabs(dist(generator)));
        uint64_t b = packUnorm<16, uint16_t>(fabs(dist(generator)));
        uint64_t a = packUnorm<16, uint16_t>(fabs(dist(generator)));
        data[i] = r | (g << 16) | (b << 32) | (a << 48);
    }

    ctx->updateImage(m_valueNoiseLut,
                     VkImageSubresourceLayers { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, desc.numLayers },
                     VkOffset3D { 0, 0, 0 },
                     desc.extent,
                     (void*) data.data(), rowPitch, layerPitch);

    ctx->emitMemoryBarrier(0,
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                           VK_ACCESS_SHADER_READ_BIT);

    DxvkImageViewCreateInfo viewInfo;
    viewInfo.type = VK_IMAGE_VIEW_TYPE_3D;
    viewInfo.format = m_valueNoiseLut->info().format;
    viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.minLevel = 0;
    viewInfo.numLevels = 1;
    viewInfo.minLayer = 0;
    viewInfo.numLayers = 1;
    m_valueNoiseLutView = m_device->createImageView(m_valueNoiseLut, viewInfo);
  }

  Rc<DxvkSampler> dxvk::Resources::getSampler(
    const VkFilter filter,
    const VkSamplerMipmapMode mipFilter,
    const VkSamplerAddressMode addressModeU,
    const VkSamplerAddressMode addressModeV,
    const VkSamplerAddressMode addressModeW,
    const VkClearColorValue borderColor/* = VkClearColorValue()*/,
    const float mipBias/* = 0*/,
    const bool useAnisotropy/* = false*/) {
    return getSampler(filter, filter, mipFilter, addressModeU, addressModeV, addressModeW, borderColor, mipBias, useAnisotropy);
  }

  Rc<DxvkSampler> dxvk::Resources::getSampler(
    const VkFilter magFilter,
    const VkFilter minFilter,
    const VkSamplerMipmapMode mipFilter,
    const VkSamplerAddressMode addressModeU,
    const VkSamplerAddressMode addressModeV,
    const VkSamplerAddressMode addressModeW,
    const VkClearColorValue borderColor/* = VkClearColorValue()*/,
    const float mipBias/* = 0*/,
    const bool useAnisotropy/* = false*/) {
    const VkPhysicalDeviceLimits& limits = m_device->properties().core.properties.limits;
    const float maxAniso = std::min(limits.maxSamplerAnisotropy, RtxOptions::maxAnisotropySamples());

    // Fill out the rest of the sample create info
    DxvkSamplerCreateInfo samplerInfo;
    samplerInfo.magFilter = magFilter;
    samplerInfo.minFilter = minFilter;
    samplerInfo.mipmapMode = mipFilter;
    samplerInfo.mipmapLodBias = mipBias;
    samplerInfo.mipmapLodMin = 0.0f;
    samplerInfo.mipmapLodMax = VK_LOD_CLAMP_NONE;
    samplerInfo.useAnisotropy = useAnisotropy;
    samplerInfo.maxAnisotropy = maxAniso;
    samplerInfo.addressModeU = addressModeU;
    samplerInfo.addressModeV = addressModeV;
    samplerInfo.addressModeW = addressModeW;
    samplerInfo.compareToDepth = VK_FALSE;
    samplerInfo.compareOp = VK_COMPARE_OP_ALWAYS;
    samplerInfo.borderColor = borderColor;
    samplerInfo.usePixelCoord = VK_FALSE;
    
    // Build a hash key to lookup the sampler in the cache.
    XXH64_hash_t key = samplerInfo.calculateHash();

    Rc<DxvkSampler> sampler;

    auto samplerIt = m_samplerCache.find(key);
    if (samplerIt == m_samplerCache.end()) {

      // Create the sampler
      sampler = m_device->createSampler(samplerInfo);

      // Add it to the cache
      m_samplerCache.insert({ key, sampler });
    } else {
      sampler = samplerIt->second;
    }

    return sampler;
  }

  Rc<DxvkSampler> dxvk::Resources::getSampler(
    const VkFilter filter,
    const VkSamplerMipmapMode mipFilter,
    const VkSamplerAddressMode addressMode,
    const float mipBias/* = 0*/,
    const bool useAnisotropy/* = false*/) {
    return getSampler(filter, mipFilter, addressMode, addressMode, addressMode, VkClearColorValue(), mipBias, useAnisotropy);
  }

  // XeSS: Get sampler with automatic XeSS-specific mip bias calculation
  Rc<DxvkSampler> dxvk::Resources::getSamplerWithXeSSMipBias(
    const VkFilter filter,
    const VkSamplerMipmapMode mipFilter,
    const VkSamplerAddressMode addressModeU,
    const VkSamplerAddressMode addressModeV,
    const VkSamplerAddressMode addressModeW,
    const VkClearColorValue borderColor/* = VkClearColorValue()*/,
    const float additionalMipBias/* = 0*/,
    const bool useAnisotropy/* = false*/) {
    
    // Calculate total mip bias
    float totalMipBias = additionalMipBias;
    
    // Add native mip bias (always applied)
    totalMipBias += RtxOptions::nativeMipBias();
    
    // Calculate upscaling mip bias for both usage and logging
    float calculatedUpscalingBias = 0.0f;
    
    // Add upscaling mip bias when XeSS is active
    if (RtxOptions::isXeSSEnabled()) {
      // Use XeSS developer guide formula: -log2(upscale_factor)
      Resources& resourceManager = m_device->getCommon()->getResources();
      calculatedUpscalingBias = -log2(resourceManager.getUpscaleRatio());
      totalMipBias += calculatedUpscalingBias;
      
      // Add XeSS-specific mip bias
      DxvkXeSS& xess = m_device->getCommon()->metaXeSS();
      if (xess.isActive()) {
        float xessMipBias = xess.calcRecommendedMipBias();
        totalMipBias += xessMipBias;
      }
    }
    
    return getSampler(filter, mipFilter, addressModeU, addressModeV, addressModeW, borderColor, totalMipBias, useAnisotropy);
  }

  Rc<DxvkSampler> dxvk::Resources::getSamplerWithXeSSMipBias(
    const VkFilter filter,
    const VkSamplerMipmapMode mipFilter,
    const VkSamplerAddressMode addrMode,
    const float additionalMipBias/* = 0*/,
    const bool useAnisotropy/* = false*/) {
    return getSamplerWithXeSSMipBias(filter, mipFilter, addrMode, addrMode, addrMode, VkClearColorValue(), additionalMipBias, useAnisotropy);
  }

  Rc<DxvkImageView> Resources::getWhiteTexture(Rc<DxvkContext> ctx) {
    if (m_whiteTex == nullptr || m_whiteTexView == nullptr) {
      DxvkImageCreateInfo desc;
      desc.type = VK_IMAGE_TYPE_2D;
      desc.format = VK_FORMAT_R8G8B8A8_UNORM;
      desc.flags = 0;
      desc.sampleCount = VK_SAMPLE_COUNT_1_BIT;
      desc.extent = VkExtent3D { 1, 1, 1 };
      desc.numLayers = 1;
      desc.mipLevels = 1;
      desc.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT
        | VK_IMAGE_USAGE_SAMPLED_BIT;
      desc.stages = VK_PIPELINE_STAGE_TRANSFER_BIT
        | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      desc.access = VK_ACCESS_TRANSFER_WRITE_BIT
        | VK_ACCESS_SHADER_READ_BIT;
      desc.tiling = VK_IMAGE_TILING_OPTIMAL;
      desc.layout = VK_IMAGE_LAYOUT_GENERAL;

      m_whiteTex = m_device->createImage(desc, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXMaterialTexture, "white");

      uint32_t rowPitch = desc.extent.width;
      uint32_t layerPitch = rowPitch * desc.extent.height;
      uint32_t data = 0xFFFFFFFF; // All white

      ctx->updateImage(m_whiteTex,
        VkImageSubresourceLayers { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, desc.numLayers },
        VkOffset3D { 0, 0, 0 },
        desc.extent,
        (void*) &data, rowPitch, layerPitch);

      ctx->emitMemoryBarrier(0,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        VK_ACCESS_SHADER_READ_BIT);

      DxvkImageViewCreateInfo viewInfo;
      viewInfo.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      viewInfo.format = m_whiteTex->info().format;
      viewInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
      viewInfo.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
      viewInfo.minLevel = 0;
      viewInfo.numLevels = 1;
      viewInfo.minLayer = 0;
      viewInfo.numLayers = 1;
      m_whiteTexView = m_device->createImageView(m_whiteTex, viewInfo);

      const XXH64_hash_t kAllWhiteHash = 0x7768697465746578; // 'whitetex' in ASCII
      m_whiteTex->setHash(kAllWhiteHash);
    }
    return m_whiteTexView;
  }

  Rc<DxvkImageView> Resources::getBlueNoiseTexture(dxvk::Rc<DxvkContext> ctx) {
    if (m_blueNoiseTex == nullptr) {
      createBlueNoiseTexture(ctx);
    }
    assert(m_blueNoiseTex != nullptr);
    assert(m_blueNoiseTexView != nullptr);

    return m_blueNoiseTexView;
  }

  Rc<DxvkImageView> Resources::getValueNoiseLut(dxvk::Rc<DxvkContext> ctx) {
    if (m_valueNoiseLut == nullptr) {
      createValueNoiseLut(ctx);
    }
    assert(m_valueNoiseLut != nullptr);
    assert(m_valueNoiseLutView != nullptr);

    return m_valueNoiseLutView;
  }

  Resources::Resource Resources::getSkyMatte(Rc<DxvkContext> ctx, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) {
      return m_skyMatte;
    }

    if (m_skyMatte.isValid() && m_skyMatte.image->info().format != format) {
      std::swap(m_skyMatte, m_previousSkyMatte);
    }

    if (!m_skyMatte.isValid() || m_skyMatte.image->info().extent != m_targetExtent ||
        m_skyMatte.image->info().format != format) {
      m_skyMatte = createImageResource(ctx, "sky matte", m_targetExtent, format,
                                       1, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D,
                                       VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    }

    assert(m_skyMatte.isValid());

    return m_skyMatte;
  }

  Resources::Resource Resources::getSkyProbe(Rc<DxvkContext> ctx, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) {
      return m_skyProbe;
    }

    if (m_skyProbe.isValid() && m_skyProbe.image->info().format != format) {
      std::swap(m_skyProbe, m_previousSkyProbe);
    }

    const uint32_t skyProbeSide = RtxOptions::skyProbeSide();

    if (!m_skyProbe.isValid() || m_skyProbe.image->info().extent.width != skyProbeSide ||
        m_skyProbe.image->info().format != format) {
      const VkExtent3D skyProbeExt = { skyProbeSide, skyProbeSide, 1 };

      m_skyProbe = createImageResource(ctx, "sky probe", skyProbeExt, format,
                                       6, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE,
                                       VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    }

    assert(m_skyProbe.isValid());

    return m_skyProbe;
  }

  Rc<DxvkImageView> Resources::getCompatibleViewForView(const Rc<DxvkImageView>& view, VkFormat format) {
    // Lazy GC
    static uint32_t lastGCFrame = 0;

    const uint32_t currentFrame = m_device->getCurrentFrameId();
    const uint32_t numFramesToKeepViews = RtxOptions::numFramesToKeepMaterialTextures();
    if (currentFrame >= lastGCFrame + numFramesToKeepViews) {
      m_viewCache.erase_if(
        [currentFrame, numFramesToKeepViews](const auto& item) {
          return currentFrame >= item->second.second + numFramesToKeepViews;
        });

      lastGCFrame = currentFrame;
    }

    if (format == view->info().format) {
      return view;
    }

    if (!areFormatsCompatible(format, view->info().format)) {
      return {};
    }

    const XXH64_hash_t hash = XXH64_std_hash<VkImage>{}(view->image()->handle()) ^
      XXH64_std_hash<VkFormat>{}(view->info().format) ^
      XXH64_std_hash<VkFormat>{}(format);

    auto& compatibleView = m_viewCache[hash];

    if (likely(compatibleView.first != nullptr)) {
      compatibleView.second = currentFrame;
      return compatibleView.first;
    }

    auto viewCreateInfo = view->info();
    viewCreateInfo.format = format;

    compatibleView.first = m_device->createImageView(view->image(), viewCreateInfo);
    compatibleView.second = currentFrame;

    return compatibleView.first;
  }

  RtxTextureFormatCompatibilityCategory Resources::getFormatCompatibilityCategory(const VkFormat format) {
    //https://registry.khronos.org/vulkan/specs/1.3-extensions/html/chap46.html#formats-compatibility-classes
    switch (format) {
    default: return RtxTextureFormatCompatibilityCategory::InvalidFormatCompatibilityCategory;
      break;
    case VK_FORMAT_R4G4_UNORM_PACK8:
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_USCALED:
    case VK_FORMAT_R8_SSCALED:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
      [[fallthrough]];
    case VK_FORMAT_R8_SRGB:
      return RtxTextureFormatCompatibilityCategory::Color_Format_8_Bits;

    case VK_FORMAT_A1B5G5R5_UNORM_PACK16:
    case VK_FORMAT_R10X6_UNORM_PACK16:
    case VK_FORMAT_R12X4_UNORM_PACK16:
    case VK_FORMAT_A4R4G4B4_UNORM_PACK16:
    case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_USCALED:
    case VK_FORMAT_R8G8_SSCALED:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_USCALED:
    case VK_FORMAT_R16_SSCALED:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT:
      [[fallthrough]];
    case VK_FORMAT_R16_SFLOAT:
      return RtxTextureFormatCompatibilityCategory::Color_Format_16_Bits;

    case VK_FORMAT_R10X6G10X6_UNORM_2PACK16:
    case VK_FORMAT_R12X4G12X4_UNORM_2PACK16:
    case VK_FORMAT_R16G16_S10_5_NV:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_USCALED:
    case VK_FORMAT_R8G8B8A8_SSCALED:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SNORM:
    case VK_FORMAT_B8G8R8A8_USCALED:
    case VK_FORMAT_B8G8R8A8_SSCALED:
    case VK_FORMAT_B8G8R8A8_UINT:
    case VK_FORMAT_B8G8R8A8_SINT:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_USCALED_PACK32:
    case VK_FORMAT_A8B8G8R8_SSCALED_PACK32:
    case VK_FORMAT_A8B8G8R8_UINT_PACK32:
    case VK_FORMAT_A8B8G8R8_SINT_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_SNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_USCALED_PACK32:
    case VK_FORMAT_A2R10G10B10_SSCALED_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_SINT_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_USCALED_PACK32:
    case VK_FORMAT_A2B10G10R10_SSCALED_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_USCALED:
    case VK_FORMAT_R16G16_SSCALED:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
      [[fallthrough]];
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
      return RtxTextureFormatCompatibilityCategory::Color_Format_32_Bits;

    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_USCALED:
    case VK_FORMAT_R16G16B16A16_SSCALED:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R64_UINT:
    case VK_FORMAT_R64_SINT:
      [[fallthrough]];
    case VK_FORMAT_R64_SFLOAT:
      return RtxTextureFormatCompatibilityCategory::Color_Format_64_Bits;

    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R64G64_UINT:
    case VK_FORMAT_R64G64_SINT:
      [[fallthrough]];
    case VK_FORMAT_R64G64_SFLOAT:
      return RtxTextureFormatCompatibilityCategory::Color_Format_128_Bits;
    case VK_FORMAT_R64G64B64A64_SFLOAT:
    case VK_FORMAT_R64G64B64A64_SINT:
      [[fallthrough]];
    case VK_FORMAT_R64G64B64A64_UINT:
      return RtxTextureFormatCompatibilityCategory::Color_Format_256_Bits;
    }
  }

  bool Resources::areFormatsCompatible(const VkFormat format1, const VkFormat format2) {
  
    const auto categoryIndex1 = getFormatCompatibilityCategory(format1);
    const auto categoryIndex2 = getFormatCompatibilityCategory(format2);

    return categoryIndex1 != RtxTextureFormatCompatibilityCategory::InvalidFormatCompatibilityCategory &&
           categoryIndex1 == categoryIndex2;
  }

  void Resources::createDownscaledResources(Rc<DxvkContext>& ctx) {
    Logger::debug("Render resolution changed, recreating rendering resources");

    // Compacted resources are allocated to the active-pixel count rather than the render resolution.
    const SparseRendering::CompactedStorageLayout compactedStorage =
      device()->getCommon()->metaSparseRendering().calculateCompactedStorageLayout(m_downscaledExtent);
    const VkExtent3D compactedExtent = compactedStorage.extent;
    m_compactedStorageCapacity = compactedStorage.capacity;
    m_compactedStorageSquaresPerRow = compactedStorage.squaresPerRow;
    m_compactedStorageExtent = compactedExtent;

    // This extent is for resources that could be compacted but are allocated dense,
    // so that they can alias a resource that is already dense.
    // Sharing an existing allocation beats a smaller allocation of their own.
    // These resources are still only ever addressed at the compacted slot,
    // so the dense extent has to contain the compacted layout.
    const VkExtent3D compactableButAtDownscaledExtentToAlias = m_downscaledExtent;

    // Explicit constant to make it clear where cross format aliasing occurs. 
    // Changing it to false requires further changes below.
    const bool allowCompatibleFormatAliasing = true;

#ifdef REMIX_DEVELOPMENT
    Resources::s_resourcesViewMap.clear();
#endif

    // GBuffer (Primary/Secondary Surfaces)
    m_raytracingOutput.m_sharedFlags = createImageResource(ctx, "shared flags", compactedExtent, VK_FORMAT_R16_UINT);

    // The compacted GBuffer needs a dense copy of the flags, because inactive pixels have no compacted slot.
    m_compactedGBufferResourcesAllocated = m_compactedStorageCapacity != 0;
    if (m_compactedGBufferResourcesAllocated) {
      m_raytracingOutput.m_sharedFlagsDense = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16_UINT, "shared flags dense", allowCompatibleFormatAliasing);
    } else {
      m_raytracingOutput.m_sharedFlagsDense.reset();
    }
    // Note: Could be B10G11R11_UFLOAT_PACK32 potentially if the precision of that is acceptable for the shared radiance.
    // Otherwise we split the channels like this to reduce memory usage (as no 3 component 16 bit float formats are very well supported),
    // this is fine because we only read/write to this texture in a coherent way so bringing in 2x many cachelines is not a problem (versus
    // random access reads where they would be a problem).
    // Addressed by pixel in every mode, so emissives refresh at every pixel each frame.
    m_raytracingOutput.m_sharedRadianceRG = createImageResource(ctx, "shared radiance RG", m_downscaledExtent, VK_FORMAT_R16G16_SFLOAT);
    m_raytracingOutput.m_sharedRadianceB = createImageResource(ctx, "shared radiance B", m_downscaledExtent, VK_FORMAT_R16_SFLOAT);
    m_raytracingOutput.m_primarySkyAttenuation = createImageResource(ctx, "primary sky attenuation", m_downscaledExtent, VK_FORMAT_R32_UINT);
    m_raytracingOutput.m_sharedMaterialData0 = createImageResource(ctx, "shared material data 0", compactedExtent, VK_FORMAT_R32_UINT);
    m_raytracingOutput.m_sharedMaterialData1 = createImageResource(ctx, "shared material data 1", compactedExtent, VK_FORMAT_R32_UINT);
    // Note: This value is isolated rather than being packed with other data (such as the alpha channel combined with the Shared Radiance RGB) so that
    // reads/writes to it do not bring in extra unneeded data into the cachelines (as we don't need that shared radiance information except in compositing).
    m_raytracingOutput.m_sharedMediumMaterialIndex = createImageResource(ctx, "shared medium material index", compactedExtent, VK_FORMAT_R32_UINT);
    m_raytracingOutput.m_sharedBiasCurrentColorMask = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R8_UNORM, "Shared Attenuation", allowCompatibleFormatAliasing);
    // The shared surface index is dense only while it hosts the disocclusion mask.
    m_disocclusionMaskForRRAllocated = needsDisocclusionMaskForRR(m_compactedStorageCapacity);
    const VkExtent3D sharedSurfaceIndexExtent = m_disocclusionMaskForRRAllocated
      ? compactableButAtDownscaledExtentToAlias
      : compactedExtent;
    m_raytracingOutput.m_sharedSurfaceIndex = AliasedResource(ctx, sharedSurfaceIndexExtent, VK_FORMAT_R32_UINT, "shared surface index", allowCompatibleFormatAliasing);

    m_raytracingOutput.m_primaryAttenuation = createImageResource(ctx, "primary attenuation", compactedExtent, VK_FORMAT_R32_UINT);
    m_raytracingOutput.m_primaryWorldShadingNormal = createImageResource(ctx, "primary world shading normal", compactedExtent, VK_FORMAT_R32_UINT);
    // RTXDI's spatial reuse and the Remix API read the shading normal at inactive pixels, which have no compacted slot.
    if (m_compactedGBufferResourcesAllocated) {
      m_raytracingOutput.m_primaryWorldShadingNormalDense = createImageResource(ctx, "primary world shading normal dense", m_downscaledExtent, VK_FORMAT_R32_UINT);
    } else {
      m_raytracingOutput.m_primaryWorldShadingNormalDense.reset();
    }
    m_raytracingOutput.m_primaryPerceptualRoughness = createImageResource(ctx, "primary perceptual roughness", m_downscaledExtent, VK_FORMAT_R8_UNORM);
    m_raytracingOutput.m_primaryLinearViewZ = createImageResource(ctx, "primary linear view Z", m_downscaledExtent, VK_FORMAT_R32_SFLOAT);
    m_raytracingOutput.m_primaryDepth = createImageResource(ctx, "primary depth", m_downscaledExtent, VK_FORMAT_R32_SFLOAT);
    m_raytracingOutput.m_primaryScreenSpaceMotionVector = createImageResource(ctx, "primary screen space motion vector", m_downscaledExtent, VK_FORMAT_R16G16_SFLOAT);
    m_raytracingOutput.m_primaryAlbedo = createImageResource(ctx, "primary albedo", compactedExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    m_raytracingOutput.m_primaryBaseReflectivity = AliasedResource(ctx, compactedExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "Primary Base Reflectivity");
    m_raytracingOutput.m_primarySpecularAlbedo = AliasedResource(m_raytracingOutput.m_primaryBaseReflectivity, ctx, compactedExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "Primary Specular Albedo");
    if (m_compactedGBufferResourcesAllocated) {
      m_raytracingOutput.m_primaryAlbedoDLSSRR = createImageResource(ctx, "primary albedo dlssrr", m_downscaledExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
      m_raytracingOutput.m_primarySpecularAlbedoDLSSRR = createImageResource(ctx, "primary specular albedo dlssrr", m_downscaledExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    } else {
      m_raytracingOutput.m_primaryAlbedoDLSSRR.reset();
      m_raytracingOutput.m_primarySpecularAlbedoDLSSRR.reset();
    }
    m_raytracingOutput.m_primaryVirtualMotionVector = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "primary virtual motion vector", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughness = createImageResource(ctx, "primary virtual world shading normal perceptual roughness", compactedExtent, VK_FORMAT_R16G16B16A16_UNORM);
    m_raytracingOutput.m_primaryHitDistance = createImageResource(ctx, "primary hit distance", compactedExtent, VK_FORMAT_R32_SFLOAT);
    m_raytracingOutput.m_primaryViewDirection = createImageResource(ctx, "primary view direction", compactedExtent, VK_FORMAT_R16G16_SNORM);
    m_raytracingOutput.m_primaryConeRadius = createImageResource(ctx, "primary cone radius", compactedExtent, VK_FORMAT_R16_SFLOAT);

    m_raytracingOutput.m_primaryWorldPositionWorldTriangleNormal[0] = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R32G32B32A32_SFLOAT, "primary world position world triangle normal 0");
    m_raytracingOutput.m_primaryWorldPositionWorldTriangleNormal[1] = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R32G32B32A32_SFLOAT, "primary world position world triangle normal 1");
    if (m_compactedGBufferResourcesAllocated) {
      m_raytracingOutput.m_primaryWorldPositionWorldTriangleNormalCompacted = AliasedResource(ctx, compactedExtent, VK_FORMAT_R32G32B32A32_SFLOAT, "primary world position world triangle normal compacted");
    } else {
      m_raytracingOutput.m_primaryWorldPositionWorldTriangleNormalCompacted.reset();
    }
    m_raytracingOutput.m_primaryPositionError = createImageResource(ctx, "primary position error", compactedExtent, VK_FORMAT_R32_SFLOAT);
    
    m_rtxdiGradientResourcesAllocated = needsRtxdiGradientResources();
    m_rtxdiIlluminanceResourcesAllocated = needsRtxdiIlluminanceResources();
    m_primaryDenoisingNormalAllocated = needsPrimaryDenoisingNormal();
    if (m_primaryDenoisingNormalAllocated) {
      m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "primary virtual world shading normal perceptual roughness denoising", true);
    } else {
      m_raytracingOutput.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.reset();
    }
    if (m_rtxdiIlluminanceResourcesAllocated) {
      m_raytracingOutput.m_primaryRtxdiIlluminance[0] = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "Primary RTXDI Illuminance 0");
      m_raytracingOutput.m_primaryRtxdiIlluminance[1] = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "Primary RTXDI Illuminance 1");
    } else {
      m_raytracingOutput.m_primaryRtxdiIlluminance[0].reset();
      m_raytracingOutput.m_primaryRtxdiIlluminance[1].reset();
    }

    m_raytracingOutput.m_primarySurfaceFlags = createImageResource(ctx, "primary surface flags", m_downscaledExtent, VK_FORMAT_R8_UINT);
    m_raytracingOutput.m_primaryDisocclusionThresholdMix = createImageResource(ctx, "primary disocclusion threshold mix", m_downscaledExtent, VK_FORMAT_R16_SFLOAT);
    // Written at Ray Reconstruction, long after the surface index it shares is last read.
    if (m_disocclusionMaskForRRAllocated) {
      m_raytracingOutput.m_primaryDisocclusionMaskForRR = AliasedResource(m_raytracingOutput.m_sharedSurfaceIndex, ctx, m_downscaledExtent, VK_FORMAT_R32_SFLOAT, "primary disocclusion mask for ray reconstruction");
    } else {
      m_raytracingOutput.m_primaryDisocclusionMaskForRR.reset();
    }

    // DLSSRR outputs (TODO: allocate only if used)
    m_raytracingOutput.m_primaryDepthDLSSRR = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R32_SFLOAT, "Primary Depth DLSSRR", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_primaryWorldShadingNormalDLSSRR = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Primary Shading Normal DLSSRR", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_primaryScreenSpaceMotionVectorDLSSRR = createImageResource(ctx, "Primary Screen Space Motion Vector DLSSRR", m_downscaledExtent, VK_FORMAT_R16G16_SFLOAT);

    m_raytracingOutput.m_secondaryAttenuation = createImageResource(ctx, "secondary attenuation", compactedExtent, VK_FORMAT_R32_UINT);
    m_raytracingOutput.m_secondaryWorldShadingNormal = createImageResource(ctx, "secondary world shading normal", compactedExtent, VK_FORMAT_R32_UINT);
    m_raytracingOutput.m_secondaryPerceptualRoughness = AliasedResource(ctx, compactableButAtDownscaledExtentToAlias, VK_FORMAT_R8_UNORM, "Secondary Perceptual Roughness", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_secondaryLinearViewZ = createImageResource(ctx, "secondary linear view z", compactedExtent, VK_FORMAT_R32_SFLOAT);
    m_raytracingOutput.m_secondaryAlbedo = createImageResource(ctx, "secondary albedo", compactedExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    m_raytracingOutput.m_secondaryBaseReflectivity = AliasedResource(ctx, compactedExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "Secondary Base Reflectivity");
    m_raytracingOutput.m_secondarySpecularAlbedo = AliasedResource(
    m_raytracingOutput.m_secondaryBaseReflectivity, ctx, compactedExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "Secondary Specular Albedo");
    // Allocated even without NRD,
    // because it also hosts the alpha blend radiance and, under the compacted GBuffer, the dense copy of PSR slot 1.
    m_raytracingOutput.m_secondaryVirtualMotionVector = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Secondary Virtual Motion Vector", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_secondaryVirtualWorldShadingNormalPerceptualRoughness = createImageResource(ctx, "secondary virtual world shading normal perceptual roughness", compactedExtent, VK_FORMAT_R16G16B16A16_UNORM);
    m_nrdDenoisingGuideResourcesAllocated = needsNrdDenoisingGuideResources();
    if (m_nrdDenoisingGuideResourcesAllocated) {
      m_raytracingOutput.m_secondaryVirtualWorldShadingNormalPerceptualRoughnessDenoising = createImageResource(ctx, "secondary virtual world shading normal perceptual roughness denoising", m_downscaledExtent, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    } else {
      m_raytracingOutput.m_secondaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.reset();
    }
    m_raytracingOutput.m_secondaryHitDistance = createImageResource(ctx, "secondary hit distance", compactedExtent, VK_FORMAT_R32_SFLOAT);
    m_raytracingOutput.m_secondaryViewDirection = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16_SNORM, "Secondary View Direction", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_secondaryWorldPositionWorldTriangleNormal = AliasedResource(ctx, compactedExtent, VK_FORMAT_R32G32B32A32_SFLOAT, "Secondary World Position World Triangle Normal", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_secondaryPositionError = AliasedResource(ctx, compactedExtent, VK_FORMAT_R32_SFLOAT, "Secondary Position Error", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_alphaBlendGBuffer = createImageResource(ctx, "alpha blend gbuffer", m_downscaledExtent, VK_FORMAT_R32G32B32A32_UINT);
    m_raytracingOutput.m_alphaBlendRadiance = AliasedResource(m_raytracingOutput.m_secondaryVirtualMotionVector, ctx, m_downscaledExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Alpha Blend Radiance");
    // Only NRD reads the secondary motion vector and sparse rendering rules NRD out,
    // so its memory is free from frame start until composite writes the alpha blend radiance.
    if (m_compactedGBufferResourcesAllocated) {
      m_raytracingOutput.m_gbufferPSRData1Dense = AliasedResource(m_raytracingOutput.m_secondaryVirtualMotionVector, ctx, m_downscaledExtent, VK_FORMAT_R32G32_UINT, "GBuffer PSR Data 1 dense");
    } else {
      m_raytracingOutput.m_gbufferPSRData1Dense.reset();
    }

    // Denoiser input and output (Primary/Secondary Surfaces with Direct/Indirect or Combined Radiance)
    // Note: A single texture is aliased for both the noisy output from the integration pass and the denoised result from NRD.
    m_raytracingOutput.m_primaryDirectDiffuseRadiance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Primary Direct Diffuse Radiance", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_primaryDirectSpecularRadiance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Primary Direct Specular Radiance", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_primaryIndirectDiffuseRadiance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Primary Indirect Diffuse Radiance Hit Distance", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_primaryIndirectSpecularRadiance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Primary Indirect Specular Radiance", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_secondaryCombinedDiffuseRadiance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Secondary Combined Diffuse Radiance", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_secondaryCombinedSpecularRadiance = AliasedResource(ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Secondary Combined Specular Radiance", allowCompatibleFormatAliasing);

    m_raytracingOutput.m_gbufferPSRData[1] = AliasedResource(m_raytracingOutput.m_primaryIndirectDiffuseRadiance, ctx, compactedExtent, VK_FORMAT_R32G32_UINT, "GBuffer PSR Data 1", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_gbufferPSRData[2] = AliasedResource(m_raytracingOutput.m_primaryDirectDiffuseRadiance, ctx, compactedExtent, VK_FORMAT_R32G32_UINT, "GBuffer PSR Data 2");

    m_raytracingOutput.m_indirectRayOriginDirection = AliasedResource(m_raytracingOutput.m_secondaryWorldPositionWorldTriangleNormal, ctx, compactedExtent, VK_FORMAT_R32G32B32A32_SFLOAT, "Indirect Ray Origin Direction");
    m_raytracingOutput.m_indirectThroughputConeRadius = AliasedResource(m_raytracingOutput.m_primaryIndirectDiffuseRadiance, ctx, compactedExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Indirect Throughput Cone Radius", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_indirectFirstSampledLobeData = AliasedResource(m_raytracingOutput.m_secondaryPositionError, ctx, compactedExtent, VK_FORMAT_R32_UINT, "Indirect First Sampled Lobe Data");
    m_raytracingOutput.m_indirectFirstHitPerceptualRoughness = AliasedResource(m_raytracingOutput.m_secondaryPerceptualRoughness, ctx, compactableButAtDownscaledExtentToAlias, VK_FORMAT_R8_UNORM, "Indirect First Hit Perceptual Roughness");
    m_raytracingOutput.m_bsdfFactor = createImageResource(ctx, "bsdf factor", compactedExtent, VK_FORMAT_R16G16_SFLOAT);

    // Final Output
    m_raytracingOutput.m_compositeOutput = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "Composite Output", allowCompatibleFormatAliasing);
    m_raytracingOutput.m_compositeOutputExtent = m_downscaledExtent;
    // The PSR passes last read the dense copy of PSR slot 2 long before composite writes the composite output.
    if (m_compactedGBufferResourcesAllocated) {
      m_raytracingOutput.m_gbufferPSRData2Dense = AliasedResource(m_raytracingOutput.m_compositeOutput, ctx, m_downscaledExtent, VK_FORMAT_R32G32_UINT, "GBuffer PSR Data 2 dense");
    } else {
      m_raytracingOutput.m_gbufferPSRData2Dense.reset();
    }

    // RTXDI Data
    m_raytracingOutput.m_gbufferLast = createImageResource(ctx, "rtxdi gbuffer last", m_downscaledExtent, VK_FORMAT_R32G32_SFLOAT);
    m_raytracingOutput.m_reprojectionConfidence = createImageResource(ctx, "rtxdi reprojection confidence", m_downscaledExtent, VK_FORMAT_R16_SFLOAT);
    if (m_rtxdiGradientResourcesAllocated) {
      m_raytracingOutput.m_rtxdiConfidence[0] = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "RTXDI Confidence 0");
      m_raytracingOutput.m_rtxdiConfidence[1] = AliasedResource(ctx, m_downscaledExtent, VK_FORMAT_R16_SFLOAT, "RTXDI Confidence 1");
    } else {
      m_raytracingOutput.m_rtxdiConfidence[0].reset();
      m_raytracingOutput.m_rtxdiConfidence[1].reset();
    }

    // RTXDI Gradients
    const VkExtent3D rtxDiGradientExtents = { (m_downscaledExtent.width + RTXDI_GRAD_FACTOR - 1) / RTXDI_GRAD_FACTOR, (m_downscaledExtent.height + RTXDI_GRAD_FACTOR - 1) / RTXDI_GRAD_FACTOR, 1 };
    if (m_rtxdiGradientResourcesAllocated) {
      m_raytracingOutput.m_rtxdiGradients = createImageResource(ctx, "rtxdi gradients", rtxDiGradientExtents, VK_FORMAT_R16G16_SFLOAT, 2);
    } else {
      m_raytracingOutput.m_rtxdiGradients.reset();
    }

    // RTXDI Best Lights - using the same downscaling factor as Gradients
    m_raytracingOutput.m_rtxdiBestLights = AliasedResource(ctx, rtxDiGradientExtents, VK_FORMAT_R16G16_UINT, "RTXDI Best Lights");

    // Two history pages and a scratch page, or one history page when gradients never compare two frames, see
    // rtxdi_reservoir_pages.slangh. The GBuffer parks the transmission PSR payload in the scratch page.
    int numReservoirBuffer = m_rtxdiGradientResourcesAllocated ? 3 : 2;
    int reservoirSize = sizeof(RTXDI_PackedReservoir);
    int renderWidthBlocks = (m_downscaledExtent.width + RTXDI_RESERVOIR_BLOCK_SIZE - 1) / RTXDI_RESERVOIR_BLOCK_SIZE;
    int renderHeightBlocks = (m_downscaledExtent.height + RTXDI_RESERVOIR_BLOCK_SIZE - 1) / RTXDI_RESERVOIR_BLOCK_SIZE;
    int reservoirBufferPixels = renderWidthBlocks * renderHeightBlocks * RTXDI_RESERVOIR_BLOCK_SIZE * RTXDI_RESERVOIR_BLOCK_SIZE;
    DxvkBufferCreateInfo rtxdiBufferInfo;
    rtxdiBufferInfo.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    rtxdiBufferInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    rtxdiBufferInfo.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    // History pages hold compacted slots. The scratch page also holds a dense transmission PSR payload.
    int reservoirPagePixels = m_compactedStorageCapacity ? int(m_compactedStorageCapacity) : reservoirBufferPixels;
    rtxdiBufferInfo.size = ((numReservoirBuffer - 1) * reservoirPagePixels + std::max(reservoirPagePixels, reservoirBufferPixels)) * reservoirSize;
    DxvkBufferCreateInfo reservoirBufferInfo = rtxdiBufferInfo;
    // The GBuffer can run as a ray tracing pipeline.
    reservoirBufferInfo.stages |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT;
    reservoirBufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    reservoirBufferInfo.access |= VK_ACCESS_TRANSFER_WRITE_BIT;
    Rc<DxvkBuffer> rtxdiReservoirBuffer = m_device->createBuffer(reservoirBufferInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "RTXDI reservoir buffer");

    // Under sparse rendering, RTXDI reuse reads the reservoirs of pixels that may not have been active since this allocation.
    // RAB_LoadReservoir treats the zero-filled records as empty reservoirs.
    ctx->clearBuffer(rtxdiReservoirBuffer, 0, rtxdiReservoirBuffer->info().size, 0);

    m_raytracingOutput.m_rtxdiReservoirBuffer = AliasedBuffer(m_device, std::move(rtxdiReservoirBuffer), "RTXDI Reservoirs");
    m_raytracingOutput.m_transmissionPSRData = AliasedBuffer(m_raytracingOutput.m_rtxdiReservoirBuffer, "Transmission PSR Data");
    
    DxvkBufferCreateInfo neeCacheInfo = rtxdiBufferInfo;
    int cellCount = NEE_CACHE_PROBE_RESOLUTION * NEE_CACHE_PROBE_RESOLUTION * NEE_CACHE_PROBE_RESOLUTION;
    neeCacheInfo.size = cellCount * NEE_CACHE_CELL_CANDIDATE_TOTAL_SIZE;
    m_raytracingOutput.m_neeCache = m_device->createBuffer(neeCacheInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "NEE Cache Buffer");
    neeCacheInfo.size = cellCount * NEE_CACHE_CELL_TASK_TOTAL_SIZE;
    m_raytracingOutput.m_neeCacheTask = m_device->createBuffer(neeCacheInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "NRR Cache Task Buffer");
    neeCacheInfo.size = cellCount * NEE_CACHE_SAMPLES * sizeof(NeeCache_PackedSample);
    m_raytracingOutput.m_neeCacheSample = m_device->createBuffer(neeCacheInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "NEE Cache Sample Buffer");
    m_raytracingOutput.m_neeCacheThreadTask = createImageResource(ctx, "radiance cache thread task", compactedExtent, VK_FORMAT_R32G32_UINT);

    // Displacement
    m_raytracingOutput.m_sharedTextureCoord = createImageResource(ctx, "displacement texture coordinate", compactedExtent, VK_FORMAT_R32G32_SFLOAT);

    // Post Effect motion blur prefilter intermediate textures
    m_raytracingOutput.m_primarySurfaceFlagsIntermediateTexture1 = AliasedResource(m_raytracingOutput.m_secondaryPerceptualRoughness, ctx, m_downscaledExtent, VK_FORMAT_R8_UINT, "Primary Surface Flags Intermediate Texture 1");
    m_raytracingOutput.m_primarySurfaceFlagsIntermediateTexture2 = AliasedResource(m_raytracingOutput.m_sharedBiasCurrentColorMask, ctx, m_downscaledExtent, VK_FORMAT_R8_UINT, "Primary Surface Flags Intermediate Texture 2");

    // GPU print buffer
    {
      const uint32_t bufferLength = kMaxFramesInFlight;

      DxvkBufferCreateInfo gpuPrintBufferInfo;
      gpuPrintBufferInfo.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      gpuPrintBufferInfo.stages = VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
      gpuPrintBufferInfo.access = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
      gpuPrintBufferInfo.size = bufferLength * sizeof(GpuPrintBufferElement);
      
      m_raytracingOutput.m_gpuPrintBuffer = m_device->createBuffer(gpuPrintBufferInfo, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, DxvkMemoryStats::Category::RTXBuffer, "GPU Print Buffer");
      GpuPrintBufferElement* gpuPrintElements = reinterpret_cast<GpuPrintBufferElement*>(m_raytracingOutput.m_gpuPrintBuffer->mapPtr(0));
     
      if (gpuPrintElements) {
        for (uint32_t i = 0; i < bufferLength; i++) {
          gpuPrintElements[i].invalidate();
        }
      }
    }

    // Sampler feedback buffer for texture streaming
    {
      // Per texture, the samples at each feedback level
      constexpr size_t sizeInBytes = SAMPLER_FEEDBACK_LEVEL_COUNT * SAMPLER_FEEDBACK_MAX_TEXTURE_COUNT * sizeof(uint32_t);
      {
        DxvkBufferCreateInfo feedInfo = {};
        {
          // Note: Transfer destination usage bit required for vkCmdFillBuffer to be used on this buffer (used for clearing sections of it),
          // transfer source used to copy from this buffer to the readback buffers.
          feedInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
          feedInfo.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT;
          feedInfo.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
          feedInfo.size = sizeInBytes;
        }
        m_raytracingOutput.m_samplerFeedbackDevice = m_device->createBuffer(
          feedInfo,
          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
          DxvkMemoryStats::Category::RTXBuffer, "Sampler Feedback Buffer");
      }
      for (Rc<DxvkBuffer>& readbackBuf : m_raytracingOutput.m_samplerFeedbackReadback) {
        DxvkBufferCreateInfo feedInfo = {};
        {
          feedInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
          feedInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
          feedInfo.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
          feedInfo.size = sizeInBytes;
        }
        // Host-cached: the texture manager reads it every frame, and reads from uncached memory are slow
        readbackBuf = m_device->createBuffer(
          feedInfo,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
          DxvkMemoryStats::Category::RTXBuffer, "Sampler Feedback Readback Buffer");

        // initial reset, as if no texture was sampled
        std::memset(readbackBuf->mapPtr(0), 0, readbackBuf->info().size);
      }
    }

    // Let other systems know of the resize
    executeResizeEventList(m_onDownscaleResize, ctx, m_downscaledExtent);

#ifdef REMIX_DEVELOPMENT
    // Cache Dynamic Aliasing Resources, which are resources that alias to different resources frame to frame. Such aliasing needs to be manually figured out by users, so we separately collect them and send notifications to users in GUI
    s_dynamicAliasingResourcesSet.clear();
    // Note: We did a little bit hack here to just get the image view and WAR the check.
    s_dynamicAliasingResourcesSet.insert(m_raytracingOutput.m_primaryWorldPositionWorldTriangleNormal[0].view(Resources::AccessType::Read, false).ptr());
    s_dynamicAliasingResourcesSet.insert(m_raytracingOutput.m_primaryWorldPositionWorldTriangleNormal[1].view(Resources::AccessType::Read, false).ptr());
    if (m_rtxdiIlluminanceResourcesAllocated) {
      s_dynamicAliasingResourcesSet.insert(m_raytracingOutput.m_primaryRtxdiIlluminance[0].view(Resources::AccessType::Read, false).ptr());
      s_dynamicAliasingResourcesSet.insert(m_raytracingOutput.m_primaryRtxdiIlluminance[1].view(Resources::AccessType::Read, false).ptr());
    }
    if (m_rtxdiGradientResourcesAllocated) {
      s_dynamicAliasingResourcesSet.insert(m_raytracingOutput.m_rtxdiConfidence[0].view(Resources::AccessType::Read, false).ptr());
      s_dynamicAliasingResourcesSet.insert(m_raytracingOutput.m_rtxdiConfidence[1].view(Resources::AccessType::Read, false).ptr());
    }
#endif
  }

  // Releases what createDownscaledResources allocates.
  // Also releases the render-resolution resources allocated later in a frame, such as in onFrameBegin,
  // which are recreated at the new resolution when they are next needed.
  void Resources::releaseDownscaledResources() {
    RaytracingOutput& output = m_raytracingOutput;

    output.m_sharedFlags.reset();
    output.m_sharedFlagsDense.reset();
    output.m_gbufferPSRData1Dense.reset();
    output.m_gbufferPSRData2Dense.reset();
    output.m_sharedRadianceRG.reset();
    output.m_sharedRadianceB.reset();
    output.m_primarySkyAttenuation.reset();
    output.m_sharedIntegrationSurfacePdf.reset();
    output.m_sharedMaterialData0.reset();
    output.m_sharedMaterialData1.reset();
    output.m_sharedMediumMaterialIndex.reset();
    output.m_sharedBiasCurrentColorMask.reset();
    output.m_sharedSurfaceIndex.reset();
    output.m_sharedSubsurfaceData.reset();
    output.m_sharedSubsurfaceDiffusionProfileData.reset();
    for (Resource& terminatorFix : output.m_sharedTerminatorFix) {
      terminatorFix.reset();
    }

    output.m_primaryAttenuation.reset();
    output.m_primaryWorldShadingNormal.reset();
    output.m_primaryWorldShadingNormalDense.reset();
    output.m_primaryPerceptualRoughness.reset();
    output.m_primaryLinearViewZ.reset();
    output.m_primaryDepth.reset();
    output.m_primaryAlbedo.reset();
    output.m_primaryBaseReflectivity.reset();
    output.m_primarySpecularAlbedo.reset();
    output.m_primaryAlbedoDLSSRR.reset();
    output.m_primarySpecularAlbedoDLSSRR.reset();
    output.m_primaryVirtualMotionVector.reset();
    output.m_primaryScreenSpaceMotionVector.reset();
    for (Resource& motionVector : output.m_dlfgScreenSpaceMotionVectorQueue) {
      motionVector.reset();
    }
    output.m_dlfgScreenSpaceMotionVector.reset();
    for (Resource& depth : output.m_dlfgDepthQueue) {
      depth.reset();
    }
    output.m_dlfgDepth.reset();
    output.m_primaryVirtualWorldShadingNormalPerceptualRoughness.reset();
    output.m_primaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.reset();
    output.m_primaryHitDistance.reset();
    output.m_primaryViewDirection.reset();
    output.m_primaryConeRadius.reset();
    for (AliasedResource& worldPosition : output.m_primaryWorldPositionWorldTriangleNormal) {
      worldPosition.reset();
    }
    output.m_primaryWorldPositionWorldTriangleNormalCompacted.reset();
    output.m_primaryPositionError.reset();
    for (AliasedResource& illuminance : output.m_primaryRtxdiIlluminance) {
      illuminance.reset();
    }
    output.m_primaryRtxdiTemporalPosition.reset();
    output.m_primarySurfaceFlags.reset();
    output.m_primaryDisocclusionThresholdMix.reset();
    output.m_primaryDisocclusionMaskForRR.reset();
    output.m_primaryObjectPicking.reset();
    output.m_primaryFirstHitSurfaceIndex.reset();

    output.m_secondaryAttenuation.reset();
    output.m_secondaryWorldShadingNormal.reset();
    output.m_secondaryPerceptualRoughness.reset();
    output.m_secondaryLinearViewZ.reset();
    output.m_secondaryAlbedo.reset();
    output.m_secondaryBaseReflectivity.reset();
    output.m_secondarySpecularAlbedo.reset();
    output.m_secondaryVirtualMotionVector.reset();
    output.m_secondaryVirtualWorldShadingNormalPerceptualRoughness.reset();
    output.m_secondaryVirtualWorldShadingNormalPerceptualRoughnessDenoising.reset();
    output.m_secondaryHitDistance.reset();
    output.m_secondaryViewDirection.reset();
    output.m_secondaryConeRadius.reset();
    output.m_secondaryWorldPositionWorldTriangleNormal.reset();
    output.m_secondaryPositionError.reset();
    output.m_alphaBlendGBuffer.reset();
    output.m_alphaBlendRadiance.reset();

    output.m_indirectRadianceHitDistance.reset();
    output.m_rayReconstructionHitDistance.reset();

    output.m_primaryDirectDiffuseRadiance.reset();
    output.m_primaryDirectSpecularRadiance.reset();
    output.m_primaryIndirectDiffuseRadiance.reset();
    output.m_primaryIndirectSpecularRadiance.reset();
    output.m_secondaryCombinedDiffuseRadiance.reset();
    output.m_secondaryCombinedSpecularRadiance.reset();

    output.m_indirectRayOriginDirection.reset();
    output.m_indirectThroughputConeRadius.reset();
    output.m_indirectFirstSampledLobeData.reset();
    output.m_indirectFirstHitPerceptualRoughness.reset();

    for (AliasedResource& psrData : output.m_gbufferPSRData) {
      psrData.reset();
    }

    output.m_primaryDepthDLSSRR.reset();
    output.m_primaryWorldShadingNormalDLSSRR.reset();
    output.m_primaryScreenSpaceMotionVectorDLSSRR.reset();

    output.m_bsdfFactor.reset();
    output.m_compositeOutput.reset();

    output.m_gbufferLast.reset();
    output.m_reprojectionConfidence.reset();
    output.m_rtxdiGradients.reset();
    for (AliasedResource& confidence : output.m_rtxdiConfidence) {
      confidence.reset();
    }
    output.m_rtxdiBestLights.reset();

    output.m_primarySurfaceFlagsIntermediateTexture1.reset();
    output.m_primarySurfaceFlagsIntermediateTexture2.reset();

    output.m_rtxdiReservoirBuffer.reset();
    output.m_transmissionPSRData.reset();

    output.m_neeCache = nullptr;
    output.m_neeCacheTask = nullptr;
    output.m_neeCacheSample = nullptr;
    output.m_neeCacheThreadTask.reset();

    output.m_sharedTextureCoord.reset();

    output.m_gpuPrintBuffer = nullptr;
    output.m_samplerFeedbackDevice = nullptr;
    for (Rc<DxvkBuffer>& readback : output.m_samplerFeedbackReadback) {
      readback = nullptr;
    }
  }

  void Resources::createTargetResources(Rc<DxvkContext>& ctx) {
    Logger::debug("Target resolution changed, recreating target resources");

    // Explicit constant to make it clear where cross format aliasing occurs
    const bool allowCompatibleFormatAliasing = true;

    m_raytracingOutput.m_finalOutput = AliasedResource(ctx, m_targetExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "final output", allowCompatibleFormatAliasing, 1, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 0, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    m_raytracingOutput.m_finalOutputExtent = m_targetExtent;

    // Post Effect intermediate textures
    m_raytracingOutput.m_postFxIntermediateTexture = AliasedResource(ctx, m_targetExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "postfx intermediate texture");
    m_raytracingOutput.m_neuralRenderingInput = AliasedResource(
      m_raytracingOutput.m_postFxIntermediateTexture, ctx, m_targetExtent, VK_FORMAT_R16G16B16A16_SFLOAT, "DLSS-NR input");

    // Let other systems know of the resize
    executeResizeEventList(m_onTargetResize, ctx, m_targetExtent);
  }

  void Resources::releaseTargetResources() {
    m_raytracingOutput.m_finalOutput.reset();
    m_raytracingOutput.m_postFxIntermediateTexture.reset();
    m_raytracingOutput.m_neuralRenderingInput.reset();
  }

  void Resources::createNeuralRenderingOutput(Rc<DxvkContext>& ctx) {
    if (m_targetExtent == m_downscaledExtent) {
      m_raytracingOutput.m_neuralRenderingOutput = AliasedResource(
        m_raytracingOutput.m_primaryWorldShadingNormalDLSSRR,
        ctx,
        m_targetExtent,
        VK_FORMAT_R16G16B16A16_SFLOAT,
        "DLSS-NR output");
    } else {
      m_raytracingOutput.m_neuralRenderingOutput = AliasedResource(
        ctx,
        m_targetExtent,
        VK_FORMAT_R16G16B16A16_SFLOAT,
        "DLSS-NR output");
    }
  }

  void Resources::executeResizeEventList(
    ResizeEventList& eventList,
    Rc<DxvkContext>& ctx,
    const VkExtent3D& extent) {
    for (auto iter = eventList.begin(); iter != eventList.end(); ) {
      auto callback = iter->lock();
      if (callback && (*callback)) {
        // Execute living events
        (*callback)(ctx, extent); // assumes these callbacks don't add more events...
        ++iter;
      } else {
        // Remove old events that are no longer in scope
        iter = eventList.erase(iter);
      }
    }
  }

  void Resources::executeResizeReleaseEventList(
    ResizeReleaseEventList& eventList,
    bool releaseDownscaled,
    bool releaseTarget) {
    for (auto iter = eventList.begin(); iter != eventList.end(); ) {
      auto callback = iter->lock();
      if (callback && (*callback)) {
        (*callback)(releaseDownscaled, releaseTarget);
        ++iter;
      } else {
        // Remove old events that are no longer in scope
        iter = eventList.erase(iter);
      }
    }
  }

  void Resources::executeFrameBeginEventList(
    FrameBeginEventList& eventList,
    Rc<DxvkContext>& ctx,
    const FrameBeginContext& frameBeginCtx) {
    for (auto iter = eventList.begin(); iter != eventList.end(); ) {
      auto callback = iter->lock();
      if (callback && (*callback)) {
        // Dispatch living events
        (*callback)(ctx, frameBeginCtx); // assumes these callbacks don't add more events...
        ++iter;
      } else {
        // Remove old events that are no longer in scope
        iter = eventList.erase(iter);
      }
    }
  }

  RtxPass::RtxPass(DxvkDevice* device) : m_events(
    [this](Rc<DxvkContext>& ctx, const VkExtent3D& extent) { onTargetResize(ctx, extent); },
    [this](Rc<DxvkContext>& ctx, const VkExtent3D& extent) { onDownscaledResize(ctx, extent); },
    [this](bool releaseDownscaled, bool releaseTarget) { onResizeRelease(releaseDownscaled, releaseTarget); },
    [this](Rc<DxvkContext>& ctx, const FrameBeginContext& frameBeginCtx) { onFrameBegin(ctx, frameBeginCtx); }) {

    device->getCommon()->getResources().addEventHandler(m_events);
  }

  void RtxPass::onFrameBegin(
    Rc<DxvkContext>& ctx,
    const FrameBeginContext& frameBeginCtx) {
    const bool prevFrameIsActive = m_isActive;
    m_isActive = isEnabled();
    if (m_isActive != prevFrameIsActive) {
      if (m_isActive) {
        if (onActivation(ctx)) {
          createTargetResource(ctx, frameBeginCtx.targetExtent);
          createDownscaledResource(ctx, frameBeginCtx.downscaledExtent);
        } else { // !onActivation()
          onDeactivation();
          m_isActive = false;
        }
      } else {
        releaseTargetResource();
        releaseDownscaledResource();
        onDeactivation();
      }
    }
  }

  // onResizeRelease has already released the old resources.
  void RtxPass::onTargetResize(Rc<DxvkContext>& ctx, const VkExtent3D& targetExtent) {
    if (m_isActive) {
      createTargetResource(ctx, targetExtent);
    }
  }

  void RtxPass::onDownscaledResize(Rc<DxvkContext>& ctx, const VkExtent3D& downscaledExtent) {
    if (m_isActive) {
      createDownscaledResource(ctx, downscaledExtent);
    }
  }

  void RtxPass::onResizeRelease(bool releaseDownscaled, bool releaseTarget) {
    if (!m_isActive) {
      return;
    }

    if (releaseTarget) {
      releaseTargetResource();
    }

    if (releaseDownscaled) {
      releaseDownscaledResource();
    }

    releaseOnResize();
  }
}  // namespace dxvk

/*
 * Copyright (c) 2024-2026, NVIDIA CORPORATION. All rights reserved.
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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>

#include "log/log.h"
#include "util_bridgecommand.h"
#include "util_devicecommand.h"
#include "util_remixapi.h"
#include "util_uploadparts.h"
#include "../../../src/util/util_remix_api_texture.h"
#include "../../../src/util/util_remix_api_version.h"
#include "../../../src/dxvk/shaders/rtx/concept/surface/surface_shared.h"

using namespace remixapi::util;

namespace remixapi {

namespace {

bool isRemixApiVersionCompatible(uint64_t appVersion) {
  constexpr uint64_t kCompiledVersion = REMIXAPI_VERSION_MAKE(
    REMIXAPI_VERSION_MAJOR,
    REMIXAPI_VERSION_MINOR,
    REMIXAPI_VERSION_PATCH);

  return remixapi_version::isClientVersionCompatible(appVersion, kCompiledVersion);
}

}

bool g_bInterfaceInitialized = false;
PFN_remixapi_BridgeCallback g_beginSceneCallback = nullptr;
PFN_remixapi_BridgeCallback g_endSceneCallback = nullptr;
PFN_remixapi_BridgeCallback g_presentCallback = nullptr;

template<typename T>
inline void send(ClientMessage& msg, const T& val) {
  msg.send_data(sizeof(T), &val);
}

template<>
inline void send(ClientMessage& msg, const remixapi_Float3D& vec3) {
  send(msg, vec3.x);
  send(msg, vec3.y);
  send(msg, vec3.z);
}

template<>
inline void send(ClientMessage& msg, const remixapi_Path& path) {
  const auto nonNullPath = (path) ? (path) : L"";
  msg.send_data(wcslen(nonNullPath) * sizeof(wchar_t), nonNullPath);
}

template<>
inline void send(ClientMessage& msg, const char* const& c_str) {
  msg.send_data((uint32_t) strlen(c_str) + 1, c_str);
}

template<typename RemixApiHandleT>
inline void sendHandle(ClientMessage& msg, const Handle<RemixApiHandleT>& handle) {
  msg.send_data(handle.uid);
}

template<>
inline void send(ClientMessage& msg, const Bool& b) {
  uint32_t boolVal = 0x0;
  boolVal |= (uint8_t)b;
  msg.send_data(boolVal);
}

template<typename SerializableT>
auto serializeAndSend(ClientMessage& msg, const SerializableT& serializable) {
  static_assert(is_serializable_v<SerializableT>, "serializeAndSend(...)  may only be called with defined Serializable<T> types");
  msg.send_data(ToRemixApiStructEnum<SerializableT::BaseT>);
  const auto serializableSize = serializable.size();
  auto pSlzd = new uint8_t[serializableSize];
  serializable.serialize(pSlzd);
  msg.send_data(serializableSize, pSlzd);
  delete pSlzd;
}

// Sends a material info and the extensions that the bridge supports.
// Each extension is preceded by a true Bool, and a false Bool ends the list.
void sendMaterialInfo(ClientMessage& c, const remixapi_MaterialInfo& info, const char* pCaller) {
  serializeAndSend<serialize::MaterialInfo>(c, info);

  const void* infoItr = &info;
  while (auto* const pNext = getPNext(infoItr)) {
    infoItr = pNext;
    switch (getSType(pNext)) {
      case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT:
      {
        auto* pOpaqueMat = static_cast<const remixapi_MaterialInfoOpaqueEXT* const>(infoItr);
        send(c, Bool::True); 
        serializeAndSend<serialize::MaterialInfoOpaque>(c, *pOpaqueMat);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SUBSURFACE_EXT:
      {
        auto* pOpaqueSubsurfaceMat = static_cast<const remixapi_MaterialInfoOpaqueSubsurfaceEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::MaterialInfoOpaqueSubsurface>(c, *pOpaqueSubsurfaceMat);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT:
      {
        auto* pTranslucentMat = static_cast<const remixapi_MaterialInfoTranslucentEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::MaterialInfoTranslucent>(c, *pTranslucentMat);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_PORTAL_EXT:
      {
        auto* pPortalMat = static_cast<const remixapi_MaterialInfoPortalEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::MaterialInfoPortal>(c, *pPortalMat);
        break;
      }
      default:
      {
        Logger::warn(format_string("[%s] Unknown sType. Skipping.", pCaller));
        break;
      }
    }
    infoItr = pNext;
  }
  send(c, Bool::False);
}

// Sends an instance info and the extensions that the bridge supports.
// Each extension is preceded by a true Bool, and a false Bool ends the list.
void sendInstanceInfo(ClientMessage& c, const remixapi_InstanceInfo& info, const char* pCaller) {
  serializeAndSend<serialize::InstanceInfo>(c, info);

  const void* infoItr = &info;
  while (auto* const pNext = getPNext(infoItr)) {
    infoItr = pNext;
    switch (getSType(pNext)) {
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_OBJECT_PICKING_EXT:
      {
        auto* pObjectPicking = static_cast<const remixapi_InstanceInfoObjectPickingEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoObjectPicking>(c, *pObjectPicking);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_OBJECT_PICKING_EXT:
      {
        auto* pParticlePicking = static_cast<const remixapi_InstanceInfoParticleObjectPickingEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoParticleObjectPicking>(c, *pParticlePicking);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT:
      {
        auto* pBlend = static_cast<const remixapi_InstanceInfoBlendEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoBlend>(c, *pBlend);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_TRANSFORMS_EXT:
      {
        auto* pXforms = static_cast<const remixapi_InstanceInfoBoneTransformsEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoTransforms>(c, *pXforms);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SYSTEM_EXT:
      {
        // Only the fields that the client's version knows are read, and the rest stay zero.
        auto particle = remixapi_InstanceInfoParticleSystemEXT {};
        const size_t knownSize = remixapi_version::clientHasParticleThinning(remixapi_version::getCallerVersion())
          ? sizeof(particle)
          : offsetof(remixapi_InstanceInfoParticleSystemEXT, thinBelowScreenSize);
        memcpy(&particle, infoItr, knownSize);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoParticleSystem>(c, particle);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SPAWN_DISTRIBUTION_EXT:
      {
        auto* pDistribution = static_cast<const remixapi_InstanceInfoParticleSpawnDistributionEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoParticleSpawnDistribution>(c, *pDistribution);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SCREEN_SIZE_EXT:
      {
        auto* pScreenSize = static_cast<const remixapi_InstanceInfoParticleScreenSizeEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoParticleScreenSize>(c, *pScreenSize);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SPAWN_MASK_EXT:
      {
        auto* pMask = static_cast<const remixapi_InstanceInfoParticleSpawnMaskEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::InstanceInfoParticleSpawnMask>(c, *pMask);
        break;
      }
      default:
      {
        Logger::warn(format_string("[%s] Unknown sType. Skipping.", pCaller));
        break;
      }
    }
  }
  send(c, Bool::False);
}


remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateMaterial(
  const remixapi_MaterialInfo* info,
  remixapi_MaterialHandle*     out_handle) {

  ASSERT_REMIXAPI_PFN_TYPE(remixapi_CreateMaterial);
  assert(info->sType == REMIXAPI_STRUCT_TYPE_MATERIAL_INFO);

  MaterialHandle newHandle;
  {
    ClientMessage c(Commands::RemixApi_CreateMaterial);

    sendMaterialInfo(c, *info, "remixapi_CreateMaterial");
    sendHandle(c, newHandle);
  }

  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyMaterial(remixapi_MaterialHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_DestroyMaterial);
  MaterialHandle materialHandle(handle);
  if(!materialHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_DestroyMaterial);
    sendHandle(c, materialHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_UpdateMaterial(
  remixapi_MaterialHandle      handle,
  const remixapi_MaterialInfo* info) {

  ASSERT_REMIXAPI_PFN_TYPE(remixapi_UpdateMaterial);
  MaterialHandle materialHandle(handle);
  if (!materialHandle.isValid() || !info || info->sType != REMIXAPI_STRUCT_TYPE_MATERIAL_INFO) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_UpdateMaterial);
    sendHandle(c, materialHandle);
    sendMaterialInfo(c, *info, "remixapi_UpdateMaterial");
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateMesh(
  const remixapi_MeshInfo* info,
  remixapi_MeshHandle*     out_handle) {

  ASSERT_REMIXAPI_PFN_TYPE(remixapi_CreateMesh);
  // The server does not send the runtime's result back, so the client rejects the meshes that the runtime rejects.
  if (!info || !out_handle || info->sType != REMIXAPI_STRUCT_TYPE_MESH_INFO ||
      info->surfaces_count == 0 || info->surfaces_values == nullptr) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  // The serialized mesh and its 32-bit size prefix must fit the 32-bit size that the bridge sends.
  if (calcMeshInfoSize(*info) > std::numeric_limits<uint32_t>::max() - sizeof(uint32_t)) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  MeshHandle newHandle;
  {
    ClientMessage c(Commands::RemixApi_CreateMesh);
    
    serializeAndSend<serialize::MeshInfo>(c, *info);

    const void* infoItr = info;
    while (auto* const pNext = getPNext(infoItr)) {
      switch (getSType(pNext)) {
        default:
        {
          Logger::warn("[remixapi_CreateMesh] Unknown sType. Skipping.");
          break;
        }
      }
    }
    sendHandle(c, newHandle);
  }
  
  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyMesh(remixapi_MeshHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_DestroyMesh);
  MeshHandle meshHandle(handle);
  if(!meshHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_DestroyMesh);
    sendHandle(c, meshHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_DrawInstance(const remixapi_InstanceInfo* info) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_DrawInstance);
  {
    ClientMessage c(Commands::RemixApi_DrawInstance);

    sendInstanceInfo(c, *info, "remixapi_DrawInstance");
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SceneInstanceAdd(
  const remixapi_InstanceInfo*  info,
  remixapi_SceneInstanceHandle* out_handle) {

  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SceneInstanceAdd);
  if (!info || info->sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO || !out_handle) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  SceneInstanceHandle newHandle;
  {
    ClientMessage c(Commands::RemixApi_SceneInstanceAdd);
    sendInstanceInfo(c, *info, "remixapi_SceneInstanceAdd");
    sendHandle(c, newHandle);
  }

  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SceneInstanceUpdate(
  remixapi_SceneInstanceHandle handle,
  const remixapi_InstanceInfo* info) {

  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SceneInstanceUpdate);
  SceneInstanceHandle instanceHandle(handle);
  if (!instanceHandle.isValid() || !info || info->sType != REMIXAPI_STRUCT_TYPE_INSTANCE_INFO) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SceneInstanceUpdate);
    sendHandle(c, instanceHandle);
    sendInstanceInfo(c, *info, "remixapi_SceneInstanceUpdate");
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SceneInstanceRemove(remixapi_SceneInstanceHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SceneInstanceRemove);
  SceneInstanceHandle instanceHandle(handle);
  if (!instanceHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SceneInstanceRemove);
    sendHandle(c, instanceHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

// Sends a light info and its extensions.
// Each extension is preceded by a true Bool, and a false Bool ends the list.
void sendLightInfo(ClientMessage& c, const remixapi_LightInfo& info, const char* pCaller) {
  // The server's runtime reads the flags, so an app older than the field must send 0.
  remixapi_LightInfo sentInfo = info;
  sentInfo.flags = remixapi_version::clientLightInfoFlags(info, remixapi_version::getCallerVersion());
  serializeAndSend<serialize::LightInfo>(c, sentInfo);

  const void* infoItr = &info;
  while (auto* const pNext = getPNext(infoItr)) {
    infoItr = pNext;
    switch (getSType(infoItr)) {
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT:
      {
        auto* pSphere = static_cast<const remixapi_LightInfoSphereEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoSphere>(c, *pSphere);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_RECT_EXT:
      {
        auto* pRect = static_cast<const remixapi_LightInfoRectEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoRect>(c, *pRect);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISK_EXT:
      {
        auto* pDisk = static_cast<const remixapi_LightInfoDiskEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoDisk>(c, *pDisk);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_CYLINDER_EXT:
      {
        auto* pCylinder = static_cast<const remixapi_LightInfoCylinderEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoCylinder>(c, *pCylinder);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT:
      {
        auto* pDistant = static_cast<const remixapi_LightInfoDistantEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoDistant>(c, *pDistant);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT:
      {
        auto* pDome = static_cast<const remixapi_LightInfoDomeEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoDome>(c, *pDome);
        break;
      }
      case REMIXAPI_STRUCT_TYPE_LIGHT_INFO_USD_EXT:
      {
        auto* pUSD = static_cast<const remixapi_LightInfoUSDEXT* const>(infoItr);
        send(c, Bool::True);
        serializeAndSend<serialize::LightInfoUSD>(c, *pUSD);
        break;
      }
      default:
      {
        Logger::warn(format_string("[%s] Unknown sType. Skipping.", pCaller));
        break;
      }
    }
  }
  send(c, Bool::False);
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateLight(
  const remixapi_LightInfo* info,
  remixapi_LightHandle*     out_handle) {
    
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_CreateLight);
  if (!info || !out_handle || info->sType != REMIXAPI_STRUCT_TYPE_LIGHT_INFO) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  // The server does not send the runtime's result back, so the client rejects the domes that the runtime rejects.
  for (const void* pNext = getPNext(info); pNext != nullptr; pNext = getPNext(pNext)) {
    if (getSType(pNext) == REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT) {
      const auto* pDome = static_cast<const remixapi_LightInfoDomeEXT*>(pNext);
      if (!std::isfinite(pDome->opacity) ||
          pDome->blendType < static_cast<int>(BlendType::kMinValue) ||
          pDome->blendType > static_cast<int>(BlendType::kMaxValue)) {
        return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
      }
      break;
    }
  }

  LightHandle newHandle;
  {
    ClientMessage c(Commands::RemixApi_CreateLight);

    sendLightInfo(c, *info, "remixapi_CreateLight");
    sendHandle(c, newHandle);
  }

  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyLight(remixapi_LightHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_DestroyLight);
  LightHandle lightHandle(handle);
  if(!lightHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_DestroyLight);
    sendHandle(c, lightHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_DrawLightInstance(remixapi_LightHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_DrawLightInstance);
  LightHandle lightHandle(handle);
  if(!lightHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_DrawLightInstance);
    sendHandle(c, lightHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SceneLightAdd(
  const remixapi_LightInfo*  info,
  remixapi_SceneLightHandle* out_handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SceneLightAdd);
  if (!info || info->sType != REMIXAPI_STRUCT_TYPE_LIGHT_INFO || !out_handle) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  SceneLightHandle newHandle;
  {
    ClientMessage c(Commands::RemixApi_SceneLightAdd);
    sendLightInfo(c, *info, "remixapi_SceneLightAdd");
    sendHandle(c, newHandle);
  }

  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SceneLightUpdate(
  remixapi_SceneLightHandle handle,
  const remixapi_LightInfo* info) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SceneLightUpdate);
  SceneLightHandle lightHandle(handle);
  if (!lightHandle.isValid() || !info || info->sType != REMIXAPI_STRUCT_TYPE_LIGHT_INFO) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SceneLightUpdate);
    sendHandle(c, lightHandle);
    sendLightInfo(c, *info, "remixapi_SceneLightUpdate");
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SceneLightRemove(remixapi_SceneLightHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SceneLightRemove);
  SceneLightHandle lightHandle(handle);
  if (!lightHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SceneLightRemove);
    sendHandle(c, lightHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateTextureFromFile(
  remixapi_Path           filePath,
  remixapi_TextureHandle* out_handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_CreateTextureFromFile);
  if (!filePath || !out_handle) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  TextureHandle newHandle;
  {
    ClientMessage c(Commands::RemixApi_CreateTextureFromFile);
    send(c, filePath);
    sendHandle(c, newHandle);
  }

  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyTexture(remixapi_TextureHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_DestroyTexture);
  TextureHandle textureHandle(handle);
  if (!textureHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_DestroyTexture);
    sendHandle(c, textureHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

// Each part repeats the header and names its byte range in the tightly packed rows.
template<typename Image, typename SendHeader>
bool sendTexturePixels(Commands::D3D9Command command, const Image& image, size_t size, SendHeader sendHeader) {
  for (size_t partOffset = 0; partOffset < size;) {
    const size_t partSize = std::min(bridge_util::kMaxUploadPartBytes, size - partOffset);
    ClientMessage c(command);
    sendHeader(c, partOffset);
    c.send_many(partOffset, partSize);
    for (size_t blobOffset = partOffset; blobOffset < partOffset + partSize;) {
      const size_t blobSize = std::min(bridge_util::kMaxUploadBlobBytes, partOffset + partSize - blobOffset);
      uint8_t* pBlob = c.begin_data_blob(blobSize);
      if (pBlob == nullptr) {
        return false;
      }
      remixapi_texture::copyPackedPixels(image, blobOffset, blobSize, pBlob);
      c.end_data_blob();
      blobOffset += blobSize;
    }
    partOffset += partSize;
  }
  return true;
}

// The client sends the members of remixapi_TextureFromMemoryInfo one by one.
// It packs the rows tightly, so the server does not need rowPitch.
static_assert(sizeof(void*) != 8 || sizeof remixapi_TextureFromMemoryInfo == 56, "recheck Bridge member list here");
static_assert(sizeof(void*) != 4 || sizeof remixapi_TextureFromMemoryInfo == 48, "recheck Bridge member list here");

remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateTextureFromMemory(
  const remixapi_TextureFromMemoryInfo* info,
  remixapi_TextureHandle*               out_handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_CreateTextureFromMemory);
  if (!info || !out_handle || !info->pixelData) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  // The server does not send the runtime's result back, so the client rejects the textures that the runtime rejects.
  // Only the server's log reports a width or height above the GPU's limit, or a format the GPU cannot generate mips for.
  const size_t pixelDataSize = remixapi_texture::pixelDataSize(*info);
  if (pixelDataSize == 0) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  TextureHandle newHandle;
  const auto sendHeader = [&](ClientMessage& c, size_t) {
    sendHandle(c, newHandle);
    send(c, info->hash);
    c.send_many(info->width, info->height, info->format, info->purpose, info->flags);
  };
  if (!sendTexturePixels(Commands::RemixApi_CreateTextureFromMemory, *info, pixelDataSize, sendHeader)) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }

  *out_handle = newHandle;

  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_UpdateTextureFromMemory(const remixapi_TexturePatchInfo* pInfo) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_UpdateTextureFromMemory);
  if (!remixapi_texture::validateBatch(pInfo)) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  // Check all IDs before sending any pixels. The handle constructor asserts on unissued IDs.
  for (uint32_t i = 0; i < pInfo->entryCount; ++i) {
    if (!TextureHandle::isIssued(reinterpret_cast<uintptr_t>(pInfo->entries[i].handle))) {
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
  }

  // Parts of concurrent batches can interleave. The first command's UID identifies the whole batch.
  UID batchId = 0;
  for (uint32_t i = 0; i < pInfo->entryCount; ++i) {
    const auto& entry = pInfo->entries[i];
    const TextureHandle handle(entry.handle);
    for (uint32_t j = 0; j < entry.patchCount; ++j) {
      const auto& patch = entry.patches[j];
      const auto sendHeader = [&](ClientMessage& c, size_t partOffset) {
        if (i == 0 && j == 0 && partOffset == 0) {
          batchId = c.get_uid();
        }
        const bool lastPatch = i + 1 == pInfo->entryCount && j + 1 == entry.patchCount;
        c.send_many(batchId, j == 0, lastPatch, handle.uid, patch.dstX, patch.dstY, patch.width, patch.height, patch.format);
      };
      if (!sendTexturePixels(Commands::RemixApi_UpdateTextureFromMemory, patch, remixapi_texture::pixelDataSize(patch), sendHeader)) {
        return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
      }
    }
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SetConfigVariable(const char* var, const char* value) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SetConfigVariable);
  if (!var || !value) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SetConfigVariable);
    send(c, var);
    send(c, value);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_GetConfigVariableResolved(remixapi_ConfigVariableResolvedInfo* pInfo) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_GetConfigVariableResolved);
  if (!pInfo || pInfo->sType != REMIXAPI_STRUCT_TYPE_CONFIG_VARIABLE_RESOLVED_INFO || !pInfo->key || pInfo->key[0] == '\0') {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  const size_t keySize = std::strlen(pInfo->key) + 1;
  if (keySize > getMaxConfigStringSize(DeviceBridge::getWriterChannel().data->get_total_size())) {
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }

  UID currentUID = 0;
  {
    ClientMessage c(Commands::RemixApi_GetConfigVariableResolved);
    currentUID = c.get_uid();
    c.send_data(static_cast<uint32_t>(keySize), pInfo->key);
    c.send_many(pInfo->value != nullptr, pInfo->value ? pInfo->valueSize : 0);
  }
  if (Result::Success != DeviceBridge::waitForCommand(Commands::Bridge_Response, 0, nullptr, true, currentUID)) {
    Logger::err("[remixapi_GetConfigVariableResolved] No response from server.");
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }

  auto status = static_cast<remixapi_ErrorCode>(DeviceBridge::get_data());
  if (status == REMIXAPI_ERROR_CODE_SUCCESS && pInfo->value) {
    void* pValue = nullptr;
    const uint32_t size = DeviceBridge::get_data(&pValue);
    if (!pValue || !size || size > pInfo->valueSize || static_cast<const char*>(pValue)[size - 1] != '\0') {
      status = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    } else {
      std::memcpy(pInfo->value, pValue, size);
      pInfo->valueSize = size;
    }
  } else if (status == REMIXAPI_ERROR_CODE_SUCCESS || status == REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL) {
    pInfo->valueSize = DeviceBridge::get_data();
  }
  DeviceBridge::consumeResponse();
  return status;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_AcquireConfigLayer(
  const char*                 path,
  float                       priority,
  float                       blendThreshold,
  remixapi_ConfigLayerHandle* out_handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_AcquireConfigLayer);
  if (!path || !out_handle) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }

  // Every call gets its own handle, which holds one reference to the runtime's layer.
  ConfigLayerHandle newHandle;
  UID currentUID = 0;
  {
    ClientMessage c(Commands::RemixApi_AcquireConfigLayer);
    currentUID = c.get_uid();
    send(c, path);
    send(c, priority);
    send(c, blendThreshold);
    sendHandle(c, newHandle);
  }

  // The server replies with the runtime's result, which tells a missing file from a loaded one.
  // The runtime waits for its render thread, so this waits as long as device creation does, not for the short ack timeout.
  if (Result::Success != DeviceBridge::waitForCommand(Commands::Bridge_Response, 0, nullptr, true, currentUID)) {
    Logger::err("[remixapi_AcquireConfigLayer] No response from server.");
    return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
  }
  const auto status = static_cast<remixapi_ErrorCode>(DeviceBridge::get_data());
  DeviceBridge::consumeResponse();
  if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
    return status;
  }

  *out_handle = newHandle;
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SetConfigLayerBlending(
  remixapi_ConfigLayerHandle handle,
  float                      strength,
  float                      blendThreshold) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SetConfigLayerBlending);
  ConfigLayerHandle layerHandle(handle);
  // The server does not send the runtime's result back, so the client rejects the values that the runtime rejects.
  if (!layerHandle.isValid() || !std::isfinite(strength) || !std::isfinite(blendThreshold)) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SetConfigLayerBlending);
    sendHandle(c, layerHandle);
    send(c, strength);
    send(c, blendThreshold);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_ReleaseConfigLayer(remixapi_ConfigLayerHandle handle) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_ReleaseConfigLayer);
  ConfigLayerHandle layerHandle(handle);
  if (!layerHandle.isValid()) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_ReleaseConfigLayer);
    sendHandle(c, layerHandle);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_SetWaterSim(const remixapi_WaterSimInfo* info) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_SetWaterSim);
  if (!info || info->sType != REMIXAPI_STRUCT_TYPE_WATER_SIM_INFO) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    ClientMessage c(Commands::RemixApi_SetWaterSim);
    send(c, info->clearAllDisturbances);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_AddWaterDisturbance(const remixapi_WaterDisturbanceInfo* info) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_AddWaterDisturbance);
  if (!info || info->sType != REMIXAPI_STRUCT_TYPE_WATER_DISTURBANCE_INFO) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  {
    const bool hasFlags = remixapi_version::clientHasWaterDisturbanceFlags(remixapi_version::getCallerVersion());
    const remixapi_WaterDisturbanceFlags flags = hasFlags ? info->flags : 0;
    const float clearStrength = (flags & REMIXAPI_WATER_DISTURBANCE_BIT_SLUDGE_CLEAR_ENABLED)
      ? info->sludgeClearStrength : 0.0f;
    ClientMessage c(Commands::RemixApi_AddWaterDisturbance);
    send(c, info->position);
    send(c, info->radius);
    send(c, info->strength);
    send(c, flags);
    send(c, clearStrength);
  }
  return REMIXAPI_ERROR_CODE_SUCCESS;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_dxvk_CreateD3D9(
  remixapi_Bool       editorModeEnabled,
  IDirect3D9Ex**      out_pD3D9) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_dxvk_CreateD3D9);
  Logger::err("[remixapi_dxvk_CreateD3D9] Not yet supported. Device used by Remix API defaults to "
                                         "most recently created by client application.");
  *out_pD3D9 = nullptr;
  return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
}

remixapi_ErrorCode REMIXAPI_CALL remixapi_dxvk_RegisterD3D9Device(IDirect3DDevice9Ex* d3d9Device) {
  ASSERT_REMIXAPI_PFN_TYPE(remixapi_dxvk_RegisterD3D9Device);
  if (!d3d9Device) {
    return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
  }
  Logger::err("[remixapi_dxvk_RegisterD3D9Device] Not yet supported. Device used by Remix API defaults to "
                                                 "most recently created by client application.");
  return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
}

// https://stackoverflow.com/a/27490954
constexpr bool strings_equal(char const * a, char const * b) {
  return *a == *b && (*a == '\0' || strings_equal(a + 1, b + 1));
}

extern "C" {

  DLLEXPORT remixapi_ErrorCode __stdcall remixapi_InitializeLibrary(
    const remixapi_InitializeLibraryInfo* info,
    remixapi_Interface*                   out_result) {

    static_assert(strings_equal(__func__, remixapi::exported_func_name::initRemixApi));
    ASSERT_REMIXAPI_PFN_TYPE(remixapi_InitializeLibrary);
    
    if (!GlobalOptions::getExposeRemixApi()) {
      Logger::err("Remix API is not enabled. This is currently an experimental feature and must be explicitly enabled \
                   in the `bridge.conf`. Please set `exposeRemixApi = True` if you are sure you want it enabled.");
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    }
    if (!info || info->sType != REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO) {
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    if (!out_result) {
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    if (!isRemixApiVersionCompatible(info->version)) {
      return REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION;
    }

    // The server only starts in Direct3DCreate9.
    // A request sent earlier would sit in the command queue ahead of the startup handshake and block it.
    if (BridgeState::getServerState() != BridgeState::ProcessState::Running) {
      Logger::err("[remixapi_InitializeLibrary] The bridge server is not running. Call Direct3DCreate9 or Direct3DCreate9Ex first.");
      return REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    }

    // The server initializes Remix at startup. Fetch the result of that initialization.
    remixapi_ErrorCode status = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    {
      UID currentUID = 0;
      {
        ClientMessage c(Commands::RemixApi_GetInitializationStatus);
        currentUID = c.get_uid();
      }
      const uint32_t timeoutMs = GlobalOptions::getAckTimeout();
      if (Result::Success != DeviceBridge::waitForCommand(Commands::Bridge_Response, timeoutMs, nullptr, true, currentUID)) {
        Logger::err("[remixapi_InitializeLibrary] No initialization status from server.");
        return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
      }
      status = static_cast<remixapi_ErrorCode>(DeviceBridge::get_data());
      DeviceBridge::consumeResponse();
    }
    if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
      return status;
    }

    // Each function carries the app's version, which the versioned fields are read by.
    auto interf = remixapi_Interface {};
    remixapi_version::visitClientVersion(info->version, [&interf](auto clientVersion) {
      constexpr uint64_t v = decltype(clientVersion)::value;
      using remixapi_version::withClientVersion;
      // interf.Startup = remixapi_Startup;
      // interf.Shutdown = remixapi_Shutdown;
      // interf.Present = remixapi_Present;
      interf.CreateMaterial = withClientVersion<v, remixapi_CreateMaterial>;
      interf.DestroyMaterial = withClientVersion<v, remixapi_DestroyMaterial>;
      interf.CreateMesh = withClientVersion<v, remixapi_CreateMesh>;
      interf.DestroyMesh = withClientVersion<v, remixapi_DestroyMesh>;
      // interf.SetupCamera = remixapi_SetupCamera;
      interf.DrawInstance = withClientVersion<v, remixapi_DrawInstance>;
      interf.CreateLight = withClientVersion<v, remixapi_CreateLight>;
      interf.DestroyLight = withClientVersion<v, remixapi_DestroyLight>;
      interf.DrawLightInstance = withClientVersion<v, remixapi_DrawLightInstance>;
      interf.SetConfigVariable = withClientVersion<v, remixapi_SetConfigVariable>;
      interf.SetWaterSim = withClientVersion<v, remixapi_SetWaterSim>;
      interf.AddWaterDisturbance = withClientVersion<v, remixapi_AddWaterDisturbance>;
      interf.SceneInstanceAdd = withClientVersion<v, remixapi_SceneInstanceAdd>;
      interf.SceneInstanceUpdate = withClientVersion<v, remixapi_SceneInstanceUpdate>;
      interf.SceneInstanceRemove = withClientVersion<v, remixapi_SceneInstanceRemove>;
      interf.UpdateMaterial = withClientVersion<v, remixapi_UpdateMaterial>;
      interf.SceneLightAdd = withClientVersion<v, remixapi_SceneLightAdd>;
      interf.SceneLightUpdate = withClientVersion<v, remixapi_SceneLightUpdate>;
      interf.SceneLightRemove = withClientVersion<v, remixapi_SceneLightRemove>;
      interf.CreateTextureFromFile = withClientVersion<v, remixapi_CreateTextureFromFile>;
      interf.DestroyTexture = withClientVersion<v, remixapi_DestroyTexture>;
      interf.AcquireConfigLayer = withClientVersion<v, remixapi_AcquireConfigLayer>;
      interf.SetConfigLayerBlending = withClientVersion<v, remixapi_SetConfigLayerBlending>;
      interf.ReleaseConfigLayer = withClientVersion<v, remixapi_ReleaseConfigLayer>;
      interf.CreateTextureFromMemory = withClientVersion<v, remixapi_CreateTextureFromMemory>;
      interf.UpdateTextureFromMemory = withClientVersion<v, remixapi_UpdateTextureFromMemory>;
      interf.GetConfigVariableResolved = withClientVersion<v, remixapi_GetConfigVariableResolved>;
      interf.dxvk_CreateD3D9 = withClientVersion<v, remixapi_dxvk_CreateD3D9>;
      interf.dxvk_RegisterD3D9Device = withClientVersion<v, remixapi_dxvk_RegisterD3D9Device>;
      // interf.dxvk_GetExternalSwapchain = remixapi_dxvk_GetExternalSwapchain;
      // interf.dxvk_GetVkImage = remixapi_dxvk_GetVkImage;
      // interf.dxvk_CopyRenderingOutput = remixapi_dxvk_CopyRenderingOutput;
      // interf.dxvk_SetDefaultOutput = remixapi_dxvk_SetDefaultOutput;
      // interf.pick_RequestObjectPicking = remixapi_pick_RequestObjectPicking;
      // interf.pick_HighlightObjects = remixapi_pick_HighlightObjects;
    });

    remixapi_version::writeClientInterface(interf, info->version, out_result);
    remixapi::g_bInterfaceInitialized = true;

    return REMIXAPI_ERROR_CODE_SUCCESS;
  }
  
  DLLEXPORT remixapi_ErrorCode __stdcall remixapi_RegisterCallbacks(
    PFN_remixapi_BridgeCallback beginSceneCallback,
    PFN_remixapi_BridgeCallback endSceneCallback,
    PFN_remixapi_BridgeCallback presentCallback) {

    static_assert(strings_equal(__func__, remixapi::exported_func_name::registerCallbacks));
    ASSERT_REMIXAPI_PFN_TYPE(remixapi_RegisterCallbacks);

    remixapi::g_beginSceneCallback = beginSceneCallback;
    remixapi::g_endSceneCallback = endSceneCallback;
    remixapi::g_presentCallback = presentCallback;
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

}

}

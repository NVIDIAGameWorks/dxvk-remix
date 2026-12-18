/*
 * Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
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

// Drives the GPU-resident scene through the 32-bit bridge and the Remix runtime,
// see documentation/GpuResidentScene.md.
// test_remix_api_runtime_app.py deploys the runtime with rtx.gpuResidentScene = True,
// and checks the colors of the panels below in a screenshot of a late frame.
// Bridged calls return before the server runs them, so the panels show whether each call took effect.
// The panels form a 3 x 3 grid in front of the camera. Each one checks one kind of call:
//   Row 0: a retained instance with two overlapping patches from UpdateTextureFromMemory,
//          an instance moved into place by SceneInstanceUpdate (blue),
//          and a removed instance (dark).
//   Row 1: a material that UpdateMaterial turns from red to green,
//          a frame-local panel with the emissive texture from CreateTextureFromFile, whose UV bounds wrap its left half to the blue half,
//          with UV bounds looping enabled by a config layer that the app acquires twice and releases once,
//          and an emissive texture from CreateTextureFromMemory.
//          The file texture has a red left half and a blue right half.
//          Both memory textures start with a green and red top half and a blue bottom half.
//          One batch patches both textures. Only the top right of this panel changes, to blue.
//   Row 2: a diffuse panel lit by a retained light that SceneLightUpdate turns from red to green,
//          a diffuse panel whose retained light SceneLightRemove removes (dark),
//          and a panel whose mesh and material are destroyed and created again with the texture file of row 1.
//          The re-created material uses a second handle for that file, after DestroyTexture released the first one.
//          The panel shows the texture only if the second handle kept it loaded.
// With --defaultScene, test_remix_api_runtime_app.py sets REMIX_TEST_DEFAULT_SCENE and leaves rtx.gpuResidentScene disabled.
// The app then draws only the two retained-light panels of row 2, with DrawInstance every frame.
// It also tests remixapi_LightInfo.flags with spot lights from CreateLight and DrawLightInstance:
//   Row 0: three walls, each lit by a spot light, with a small blocker in front of it.
//          A player-model blocker shadows the wall of a light without flags.
//          It casts no shadow from a light with the NO_PLAYER_MODEL_SHADOW flag.
//          An ordinary blocker still shadows the wall of that light.
//   Row 1: a green player-model panel that a light with the flag still lights.
// The blockers are above the camera's view of the probed wall centers.
// Every mesh has hash 0. A third panel mesh is created and destroyed before the first frame,
// so the lit panel also shows that the runtime gave the meshes distinct handles.
// Both modes also create a texture from a missing file and destroy it.
// The server never maps that handle, so the destroy must not stop the server.
// Both modes check the results of AcquireConfigLayer and read the resolved value after the layer takes effect.
// The camera comes from a D3D9 draw, as the bridge does not forward SetupCamera.
// While the GPU-resident scene is enabled, that draw only sets the camera and is not ray traced.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "test_remix_api_bridge_app.h"
#include "../../../src/util/util_uploadparts.h"

using namespace bridge_app_test;

namespace {
  // Keep these in sync with test_remix_api_runtime_app.py.
  constexpr UINT kWidth = 640;
  constexpr UINT kHeight = 480;
  constexpr float kFovYDegrees = 60.0f;
  constexpr float kPanelDistance = 10.0f;
  constexpr float kPanelSpacingX = 5.0f;
  constexpr float kPanelSpacingY = 3.5f;
  constexpr float kPanelHalfSize = 1.2f;

  constexpr int kFrameCount = 70;
  constexpr int kChangeFrame = 10;

  // A string that fills half the channel leaves no room for the reply headers when the ring wraps.
  constexpr uint32_t kServerChannelBytes = 128 * 1024;
  constexpr char kLargeOption[] = "rtx.captureTimestampReplacement";

  // The memory texture takes two upload parts, and the second part is a little shorter than the first.
  constexpr uint32_t kMemoryTextureWidth = 2048;
  constexpr uint32_t kMemoryTextureRowsPerPart = static_cast<uint32_t>(bridge_util::kMaxUploadPartBytes / (kMemoryTextureWidth * 4));
  constexpr uint32_t kMemoryTextureHeight = 2 * kMemoryTextureRowsPerPart - 64;

  struct Vec3 {
    float x;
    float y;
    float z;
  };

  remixapi_Interface g_remix = {};
  bool g_passed = true;
  bool g_defaultScene = false;
  // The default scene path uses the material hashes as handles, and the GPU-resident scene ignores them.
  uint64_t g_nextHash = 1;

  void expectStatus(const remixapi_ErrorCode status, const remixapi_ErrorCode expected, const char* what) {
    if (status != expected) {
      std::printf("FAILED: %s returned %u instead of %u.\n", what, static_cast<unsigned>(status), static_cast<unsigned>(expected));
      std::fflush(stdout);
      g_passed = false;
    }
  }

  void checkStatus(const remixapi_ErrorCode status, const char* what) {
    expectStatus(status, REMIXAPI_ERROR_CODE_SUCCESS, what);
  }

  Vec3 panelCenter(const int column, const int row) {
    return { (static_cast<float>(column) - 1.0f) * kPanelSpacingX,
             (1.0f - static_cast<float>(row)) * kPanelSpacingY,
             kPanelDistance };
  }

  HWND createWindow() {
    WNDCLASSW windowClass = {};
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"RemixApiGpuResidentSceneTest";
    RegisterClassW(&windowClass);
    RECT rect = { 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    const HWND hWnd = CreateWindowExW(0, windowClass.lpszClassName, L"Remix API GPU-resident scene test",
                                      WS_OVERLAPPEDWINDOW, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
                                      nullptr, nullptr, windowClass.hInstance, nullptr);
    if (hWnd != nullptr) {
      ShowWindow(hWnd, SW_SHOWDEFAULT);
    }
    return hWnd;
  }

  std::wstring exeDirectory() {
    wchar_t exePath[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    const std::wstring path(exePath, len);
    return path.substr(0, path.find_last_of(L"\\/") + 1);
  }

  // Writes a 2 x 2 RGBA8 sRGB texture with a red left half and a blue right half as a DDS file.
  std::wstring writeHalvesTexture() {
    const std::wstring path = exeDirectory() + L"gpu_resident_halves.dds";
    std::ofstream file(path.c_str(), std::ios::binary);
    const auto write = [&file](const uint32_t value, uint32_t count = 1) {
      while (count--) {
        file.write(reinterpret_cast<const char*>(&value), sizeof(value));
      }
    };
    write(0x20534444);  // "DDS "
    write(124);         // Header size
    write(0x100F);      // Flags: caps, height, width, pitch, pixel format
    write(2);           // Height
    write(2);           // Width
    write(8);           // Pitch
    write(0, 2);        // Depth and mip count
    write(0, 11);       // Reserved
    write(32);          // Pixel format size
    write(0x4);         // Pixel format flags: four character code
    write(0x30315844);  // "DX10"
    write(0, 5);        // Bit count and masks
    write(0x1000);      // Caps: texture
    write(0, 4);        // Caps 2 to 4 and reserved
    write(29);          // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    write(3);           // Texture 2D
    write(0);           // Misc flags
    write(1);           // Array size
    write(0);           // Misc flags 2
    const uint8_t texels[] = { 255, 0, 0, 255,  0, 0, 255, 255,
                               255, 0, 0, 255,  0, 0, 255, 255 };
    file.write(reinterpret_cast<const char*>(texels), sizeof(texels));
    return path;
  }

  // Writes a conf file that enables UV bounds looping, and returns its absolute path.
  std::string writeLayerConf() {
    char exePath[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    const std::string path(exePath, len);
    const std::string confPath = path.substr(0, path.find_last_of("\\/") + 1) + "gpu_resident_layer.conf";
    std::ofstream conf(confPath);
    conf << "rtx.materials.enableUvBoundsLooping = True\n";
    conf << kLargeOption << " = " << std::string(kServerChannelBytes / 2, 'x') << '\n';
    return confPath;
  }

  // Creates a BGRA8 sRGB texture.
  // The rows of the first upload part have a green left half and a red right half.
  // The rows of the second upload part are blue.
  remixapi_TextureHandle createTwoPartTextureFromMemory(uint64_t hash) {
    std::vector<uint8_t> pixels(size_t(kMemoryTextureWidth) * kMemoryTextureHeight * 4);
    for (size_t pixel = 0; pixel < pixels.size() / 4; ++pixel) {
      const bool secondPart = pixel / kMemoryTextureWidth >= kMemoryTextureRowsPerPart;
      const bool left = pixel % kMemoryTextureWidth < kMemoryTextureWidth / 2;
      pixels[pixel * 4 + 0] = secondPart ? 255 : 0;
      pixels[pixel * 4 + 1] = !secondPart && left ? 255 : 0;
      pixels[pixel * 4 + 2] = !secondPart && !left ? 255 : 0;
      pixels[pixel * 4 + 3] = 255;
    }
    remixapi_TextureFromMemoryInfo info = {};
    {
      info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO;
      info.hash = hash;
      info.pixelData = pixels.data();
      info.width = kMemoryTextureWidth;
      info.height = kMemoryTextureHeight;
      info.format = REMIXAPI_IMAGE_FORMAT_BGRA8_SRGB;
      info.purpose = REMIXAPI_TEXTURE_PURPOSE_COLOR;
      info.flags = REMIXAPI_TEXTURE_FROM_MEMORY_BIT_NO_MIPMAPS;
    }
    remixapi_TextureHandle texture = nullptr;
    checkStatus(g_remix.CreateTextureFromMemory(&info, &texture), "CreateTextureFromMemory");
    return texture;
  }

  void patchTextures(remixapi_TextureHandle first, remixapi_TextureHandle second, remixapi_TextureHandle file) {
    constexpr uint32_t kHalfWidth = kMemoryTextureWidth / 2;
    constexpr uint32_t kStride = kMemoryTextureWidth + kHalfWidth;
    constexpr uint32_t kPitch = kStride * sizeof(uint32_t);
    constexpr auto kFormat = REMIXAPI_IMAGE_FORMAT_BGRA8_SRGB;

    // The first patch fills two parts, blue then red. The second uses the green padding to overwrite the top right.
    std::vector<uint32_t> pixels(kStride * kMemoryTextureHeight, 0xff00ff00);
    for (uint32_t row = 0; row < kMemoryTextureHeight; ++row) {
      std::fill_n(pixels.data() + row * kStride, kMemoryTextureWidth, row < kMemoryTextureRowsPerPart ? 0xff0000ff : 0xffff0000);
    }
    const auto* pData = reinterpret_cast<const uint8_t*>(pixels.data());
    const remixapi_TexturePatch patches[] = {
      { 0, 0, kMemoryTextureWidth, kMemoryTextureHeight, pData, kPitch, kFormat },
      { kHalfWidth, 0, kHalfWidth, kMemoryTextureRowsPerPart, pData + kMemoryTextureWidth * sizeof(uint32_t), kPitch, kFormat },
    };
    remixapi_TexturePatch blue = { kHalfWidth, 0, kHalfWidth, kMemoryTextureRowsPerPart, pData, 1, kFormat };

    // The two file panels must stay red and blue even when a matching green patch targets their texture.
    const remixapi_TexturePatch green = { 0, 0, 2, 2, patches[1].pixelData, kPitch, REMIXAPI_IMAGE_FORMAT_RGBA8_SRGB };

    // If a rejected batch applies its first entry, the untouched texels of the second texture will change.
    remixapi_TextureBatchEntry entries[] = { { second, 1, patches }, { file, 1, &green }, { second, 1, &blue } };
    const remixapi_TexturePatchInfo info = { REMIXAPI_STRUCT_TYPE_TEXTURE_PATCH_INFO, nullptr, 3, entries };
    expectStatus(g_remix.UpdateTextureFromMemory(&info), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "UpdateTextureFromMemory(short pitch)");

    entries[0] = { first, 2, patches };
    blue.rowPitch = kPitch;
    checkStatus(g_remix.UpdateTextureFromMemory(&info), "UpdateTextureFromMemory");
  }

  remixapi_MaterialInfoOpaqueEXT makeOpaque(const remixapi_Float3D albedo) {
    remixapi_MaterialInfoOpaqueEXT opaque = {};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = albedo;
    opaque.opacityConstant = 1.0f;
    opaque.roughnessConstant = 0.8f;
    opaque.thinFilmThickness_value = 200.0f;
    opaque.useDrawCallAlphaState = true;
    opaque.alphaTestType = 7;  // Always
    opaque.enableDlssControlMask = true;
    opaque.dlssControlMaskIntensity = 1.0f;
    opaque.dlssControlMaskToneStrength = 0.3f;
    opaque.dlssControlMaskStructuralStrength = 0.7f;
    opaque.textureScale_value = { 1.0f, 1.0f };
    return opaque;
  }

  remixapi_MaterialInfo makeMaterialInfo(remixapi_MaterialInfoOpaqueEXT& opaque) {
    remixapi_MaterialInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &opaque;
    info.hash = g_nextHash++;
    info.spriteSheetRow = 1;
    info.spriteSheetCol = 1;
    info.filterMode = 1;
    info.wrapModeU = 1;
    info.wrapModeV = 1;
    return info;
  }

  remixapi_MaterialHandle createEmissiveMaterial(const remixapi_Float3D color, const remixapi_TextureHandle emissiveTexture = nullptr) {
    remixapi_MaterialInfoOpaqueEXT opaque = makeOpaque({ 0.0f, 0.0f, 0.0f });
    remixapi_MaterialInfo info = makeMaterialInfo(opaque);
    info.emissiveColorConstant = color;
    info.emissiveIntensity = 3.0f;
    info.emissiveTexture = emissiveTexture;
    remixapi_MaterialHandle material = nullptr;
    checkStatus(g_remix.CreateMaterial(&info, &material), "CreateMaterial(emissive)");
    return material;
  }

  // Holds the half-float UV bounds that select the right half of a texture, as min.u, min.v, max.u and max.v.
  constexpr uint16_t kRightHalfTexcoordBounds[4] = { 0x3800, 0x0000, 0x3C00, 0x3C00 };

  // A square panel around the origin, facing the camera.
  remixapi_MeshHandle createPanel(const remixapi_MaterialHandle material, const uint16_t* texcoordBounds = nullptr) {
    const float s = kPanelHalfSize;
    remixapi_HardcodedVertex vertices[4] = {
      { { -s, -s, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 1.0f }, 0xFFFFFFFF },
      { {  s, -s, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 1.0f, 1.0f }, 0xFFFFFFFF },
      { {  s,  s, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 1.0f, 0.0f }, 0xFFFFFFFF },
      { { -s,  s, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f }, 0xFFFFFFFF },
    };
    if (texcoordBounds != nullptr) {
      for (remixapi_HardcodedVertex& vertex : vertices) {
        std::copy(texcoordBounds, texcoordBounds + 4, vertex.texcoordBounds);
      }
    }
    const uint32_t indices[6] = { 0, 2, 1, 0, 3, 2 };
    remixapi_MeshInfoSurfaceTriangles surface = {};
    surface.vertices_values = vertices;
    surface.vertices_count = 4;
    surface.indices_values = indices;
    surface.indices_count = 6;
    surface.material = material;
    if (texcoordBounds != nullptr) {
      surface.flags = REMIXAPI_MESH_INFO_SURFACE_TRIANGLES_BIT_TEXCOORD_BOUNDS;
    }
    remixapi_MeshInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    // The runtime creates the mesh handles, so meshes do not need distinct hashes.
    info.hash = 0;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    remixapi_MeshHandle mesh = nullptr;
    checkStatus(g_remix.CreateMesh(&info, &mesh), "CreateMesh");
    return mesh;
  }

  remixapi_InstanceInfo makeInstanceInfo(const remixapi_MeshHandle mesh, const Vec3& position) {
    remixapi_InstanceInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    info.mesh = mesh;
    info.transform = { {
      { 1.0f, 0.0f, 0.0f, position.x },
      { 0.0f, 1.0f, 0.0f, position.y },
      { 0.0f, 0.0f, 1.0f, position.z },
    } };
    info.doubleSided = true;
    return info;
  }

  // A small sphere light in front of a panel.
  remixapi_LightInfoSphereEXT makePanelSphere(const Vec3& panel) {
    remixapi_LightInfoSphereEXT sphere = {};
    sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
    sphere.position = { panel.x, panel.y, panel.z - 1.0f };
    sphere.radius = 0.25f;
    return sphere;
  }

  remixapi_LightInfo makeLightInfo(remixapi_LightInfoSphereEXT& sphere, const remixapi_Float3D radiance) {
    remixapi_LightInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
    info.pNext = &sphere;
    info.radiance = radiance;
    return info;
  }

  remixapi_SceneInstanceHandle addInstance(const remixapi_MeshHandle mesh, const Vec3& position) {
    const remixapi_InstanceInfo info = makeInstanceInfo(mesh, position);
    remixapi_SceneInstanceHandle instance = nullptr;
    checkStatus(g_remix.SceneInstanceAdd(&info, &instance), "SceneInstanceAdd");
    return instance;
  }

  D3DMATRIX identity() {
    D3DMATRIX m = {};
    m._11 = m._22 = m._33 = m._44 = 1.0f;
    return m;
  }

  // A left-handed perspective projection, as D3DXMatrixPerspectiveFovLH builds it.
  D3DMATRIX perspective() {
    constexpr float kNear = 0.1f;
    constexpr float kFar = 100.0f;
    const float yScale = 1.0f / std::tan(kFovYDegrees * 3.14159265f / 360.0f);
    D3DMATRIX m = {};
    m._11 = yScale * static_cast<float>(kHeight) / static_cast<float>(kWidth);
    m._22 = yScale;
    m._33 = kFar / (kFar - kNear);
    m._34 = 1.0f;
    m._43 = -kNear * kFar / (kFar - kNear);
    return m;
  }

  struct ShadowScene {
    remixapi_MeshHandle wall = nullptr;
    remixapi_MeshHandle blocker = nullptr;
    remixapi_MeshHandle playerPanel = nullptr;
    remixapi_MaterialHandle diffuse = nullptr;
    remixapi_MaterialHandle green = nullptr;
    std::vector<remixapi_LightHandle> lights;
  };

  struct Scene {
    remixapi_MeshHandle retained = nullptr;
    remixapi_MeshHandle moved = nullptr;
    remixapi_MeshHandle removed = nullptr;
    remixapi_MeshHandle updatedMaterialPanel = nullptr;
    remixapi_MeshHandle frameLocal = nullptr;
    remixapi_MeshHandle textured = nullptr;
    remixapi_MeshHandle recreated = nullptr;
    remixapi_MeshHandle lit = nullptr;
    remixapi_MeshHandle unlit = nullptr;
    remixapi_MaterialHandle updatedMaterial = nullptr;
    remixapi_MaterialHandle recreatedMaterial = nullptr;
    remixapi_TextureHandle texture = nullptr;
    remixapi_TextureHandle sameFileTexture = nullptr;
    remixapi_TextureHandle memoryTexture = nullptr;
    remixapi_TextureHandle patchedTexture = nullptr;
    std::vector<remixapi_MaterialHandle> materials;
    std::vector<remixapi_SceneInstanceHandle> instances;
    remixapi_SceneInstanceHandle movedInstance = nullptr;
    remixapi_SceneInstanceHandle removedInstance = nullptr;
    remixapi_SceneInstanceHandle recreatedInstance = nullptr;
    remixapi_SceneLightHandle light = nullptr;
    remixapi_SceneLightHandle removedLight = nullptr;
    remixapi_ConfigLayerHandle layer = nullptr;
    remixapi_ConfigLayerHandle sameLayer = nullptr;
    ShadowScene shadow;
  };

  // Acquires the layer twice, which gives two handles to one runtime layer, and blends it in fully.
  void acquireLayers(Scene& scene, const std::string& confPath) {
    auto info = remixapi_ConfigVariableResolvedInfo_init();
    info.key = kLargeOption;
    checkStatus(g_remix.GetConfigVariableResolved(&info), "GetConfigVariableResolved(before layer)");

    checkStatus(g_remix.AcquireConfigLayer(confPath.c_str(), 5000.0f, 0.5f, &scene.layer), "AcquireConfigLayer");
    checkStatus(g_remix.AcquireConfigLayer(confPath.c_str(), 5000.0f, 0.5f, &scene.sameLayer), "AcquireConfigLayer(same layer)");
    if (scene.layer == scene.sameLayer) {
      logLine("FAILED: Two AcquireConfigLayer calls returned the same handle.");
      g_passed = false;
    }

    remixapi_ConfigLayerHandle rejected = nullptr;
    const std::string missingPath = confPath + ".missing";
    expectStatus(g_remix.AcquireConfigLayer(missingPath.c_str(), 5000.0f, 0.5f, &rejected),
                 REMIXAPI_ERROR_CODE_GENERAL_FAILURE, "AcquireConfigLayer(missing file)");
    expectStatus(g_remix.AcquireConfigLayer(confPath.c_str(), std::numeric_limits<float>::quiet_NaN(), 0.5f, &rejected),
                 REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "AcquireConfigLayer(NaN priority)");
    expectStatus(g_remix.SetConfigLayerBlending(scene.layer, std::numeric_limits<float>::infinity(), 0.5f),
                 REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SetConfigLayerBlending(infinite strength)");

    checkStatus(g_remix.SetConfigLayerBlending(scene.layer, 1.0f, 0.5f), "SetConfigLayerBlending");
  }

  void checkResolvedValue() {
    auto info = remixapi_ConfigVariableResolvedInfo_init();
    expectStatus(g_remix.GetConfigVariableResolved(&info), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
                 "GetConfigVariableResolved(null key)");
    info.key = "rtx.unknownBridgeTestOption";
    expectStatus(g_remix.SetConfigVariable(info.key, nullptr), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS,
                 "SetConfigVariable(null value)");
    checkStatus(g_remix.SetConfigVariable(info.key, "True"), "SetConfigVariable(one-way)");
    expectStatus(g_remix.GetConfigVariableResolved(&info), REMIXAPI_ERROR_CODE_GENERAL_FAILURE,
                 "GetConfigVariableResolved(unknown key)");

    info.key = kLargeOption;
    expectStatus(g_remix.GetConfigVariableResolved(&info), REMIXAPI_ERROR_CODE_GENERAL_FAILURE,
                 "GetConfigVariableResolved(oversized size query)");
    std::string buffer(kServerChannelBytes / 2 + 1, '#');
    info.value = buffer.data();
    info.valueSize = 1;
    expectStatus(g_remix.GetConfigVariableResolved(&info), REMIXAPI_ERROR_CODE_GENERAL_FAILURE,
                 "GetConfigVariableResolved(oversized short buffer)");
    info.valueSize = buffer.size();
    expectStatus(g_remix.GetConfigVariableResolved(&info), REMIXAPI_ERROR_CODE_GENERAL_FAILURE,
                 "GetConfigVariableResolved(oversized full buffer)");

    info = remixapi_ConfigVariableResolvedInfo_init();
    info.key = "rtx.materials.enableUvBoundsLooping";
    checkStatus(g_remix.SetConfigVariable(info.key, "invalid"), "SetConfigVariable(one-way invalid value)");
    constexpr char kExpected[] = "True";
    checkStatus(g_remix.GetConfigVariableResolved(&info), "GetConfigVariableResolved(size)");
    if (info.valueSize != sizeof(kExpected)) {
      logLine("FAILED: The size query must include the terminator.");
      g_passed = false;
    }

    std::array<char, sizeof(kExpected)> value;
    value.fill('#');
    const auto untouched = value;
    info.value = value.data();
    info.valueSize = value.size() - 1;
    expectStatus(g_remix.GetConfigVariableResolved(&info), REMIXAPI_ERROR_CODE_BUFFER_TOO_SMALL,
                 "GetConfigVariableResolved(short buffer)");
    if (info.valueSize != value.size() || value != untouched) {
      logLine("FAILED: A short buffer must stay untouched and report the required size.");
      g_passed = false;
    }

    info.valueSize = value.size();
    checkStatus(g_remix.GetConfigVariableResolved(&info), "GetConfigVariableResolved(exact fit)");
    if (info.valueSize != value.size() || std::memcmp(value.data(), kExpected, sizeof(kExpected))) {
      logLine("FAILED: The config layer should enable UV bounds looping.");
      g_passed = false;
    }
  }

  void addLights(Scene& scene) {
    remixapi_LightInfoSphereEXT sphere = makePanelSphere(panelCenter(0, 2));
    const remixapi_LightInfo lightInfo = makeLightInfo(sphere, { 80.0f, 0.0f, 0.0f });
    checkStatus(g_remix.SceneLightAdd(&lightInfo, &scene.light), "SceneLightAdd");

    remixapi_LightInfoSphereEXT removedSphere = makePanelSphere(panelCenter(1, 2));
    const remixapi_LightInfo removedLightInfo = makeLightInfo(removedSphere, { 80.0f, 80.0f, 80.0f });
    checkStatus(g_remix.SceneLightAdd(&removedLightInfo, &scene.removedLight), "SceneLightAdd(removed)");
  }

  void changeLights(Scene& scene) {
    remixapi_LightInfoSphereEXT sphere = makePanelSphere(panelCenter(0, 2));
    const remixapi_LightInfo lightInfo = makeLightInfo(sphere, { 0.0f, 80.0f, 0.0f });
    checkStatus(g_remix.SceneLightUpdate(scene.light, &lightInfo), "SceneLightUpdate");

    checkStatus(g_remix.SceneLightRemove(scene.removedLight), "SceneLightRemove(removed)");
    scene.removedLight = nullptr;
  }

  remixapi_MaterialHandle createDiffuseMaterial() {
    remixapi_MaterialInfoOpaqueEXT diffuseOpaque = makeOpaque({ 0.8f, 0.8f, 0.8f });
    const remixapi_MaterialInfo diffuseInfo = makeMaterialInfo(diffuseOpaque);
    remixapi_MaterialHandle diffuse = nullptr;
    checkStatus(g_remix.CreateMaterial(&diffuseInfo, &diffuse), "CreateMaterial(diffuse)");
    return diffuse;
  }

  constexpr float kBlockerScale = 0.4f;
  constexpr remixapi_InstanceCategoryFlags kPlayerModel = REMIXAPI_INSTANCE_CATEGORY_BIT_THIRD_PERSON_PLAYER_MODEL;

  Vec3 offset(const Vec3& v, const float y, const float z) {
    return { v.x, v.y + y, v.z + z };
  }

  // A spot light 1.8 above and 3 in front of a wall, aimed at the wall's center.
  remixapi_LightHandle createSpotLight(const Vec3& wall, const remixapi_LightInfoFlags flags, const uint64_t hash) {
    const Vec3 position = offset(wall, 1.8f, -3.0f);
    const float length = std::sqrt(1.8f * 1.8f + 3.0f * 3.0f);
    remixapi_LightInfoSphereEXT sphere = {};
    sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
    sphere.position = { position.x, position.y, position.z };
    sphere.radius = 0.25f;
    sphere.shaping_hasvalue = true;
    sphere.shaping_value.direction = { 0.0f, -1.8f / length, 3.0f / length };
    sphere.shaping_value.coneAngleDegrees = 25.0f;
    sphere.shaping_value.coneSoftness = 0.05f;
    sphere.volumetricRadianceScale = 1.0f;
    remixapi_LightInfo info = makeLightInfo(sphere, { 600.0f, 600.0f, 600.0f });
    info.hash = hash;
    info.flags = flags;
    remixapi_LightHandle light = nullptr;
    checkStatus(g_remix.CreateLight(&info, &light), "CreateLight(spot)");
    return light;
  }

  remixapi_InstanceInfo makeShadowInstanceInfo(const remixapi_MeshHandle mesh, const Vec3& position, const float scale,
                                               const remixapi_InstanceCategoryFlags categoryFlags) {
    remixapi_InstanceInfo info = makeInstanceInfo(mesh, position);
    for (int axis = 0; axis < 3; ++axis) {
      info.transform.matrix[axis][axis] = scale;
    }
    info.categoryFlags = categoryFlags;
    return info;
  }

  void createShadowScene(ShadowScene& shadow) {
    const remixapi_MaterialHandle diffuse = createDiffuseMaterial();
    remixapi_MaterialInfoOpaqueEXT greenOpaque = makeOpaque({ 0.1f, 0.8f, 0.1f });
    const remixapi_MaterialInfo greenInfo = makeMaterialInfo(greenOpaque);
    checkStatus(g_remix.CreateMaterial(&greenInfo, &shadow.green), "CreateMaterial(green)");
    shadow.diffuse = diffuse;
    shadow.wall = createPanel(diffuse);
    shadow.blocker = createPanel(diffuse);
    shadow.playerPanel = createPanel(shadow.green);

    constexpr remixapi_LightInfoFlags kNoPlayerShadow = REMIXAPI_LIGHT_INFO_FLAG_BIT_NO_PLAYER_MODEL_SHADOW;
    shadow.lights.push_back(createSpotLight(panelCenter(0, 0), 0, 0x5348414430));
    shadow.lights.push_back(createSpotLight(panelCenter(1, 0), kNoPlayerShadow, 0x5348414431));
    shadow.lights.push_back(createSpotLight(panelCenter(2, 0), kNoPlayerShadow, 0x5348414432));

    // A narrow cone keeps this light off the dark panel of row 2.
    remixapi_LightInfoSphereEXT sphere = makePanelSphere(panelCenter(1, 1));
    sphere.shaping_hasvalue = true;
    sphere.shaping_value.direction = { 0.0f, 0.0f, 1.0f };
    sphere.shaping_value.coneAngleDegrees = 30.0f;
    sphere.shaping_value.coneSoftness = 0.05f;
    remixapi_LightInfo info = makeLightInfo(sphere, { 80.0f, 80.0f, 80.0f });
    info.hash = 0x5348414433;
    info.flags = kNoPlayerShadow;
    remixapi_LightHandle light = nullptr;
    checkStatus(g_remix.CreateLight(&info, &light), "CreateLight(player panel)");
    shadow.lights.push_back(light);
  }

  void drawShadowScene(const ShadowScene& shadow) {
    for (int column = 0; column < 3; ++column) {
      const Vec3 wall = panelCenter(column, 0);
      const remixapi_InstanceInfo wallInfo = makeInstanceInfo(shadow.wall, wall);
      checkStatus(g_remix.DrawInstance(&wallInfo), "DrawInstance(wall)");
      const remixapi_InstanceInfo blockerInfo = makeShadowInstanceInfo(shadow.blocker, offset(wall, 0.9f, -1.5f), kBlockerScale,
                                                                       column < 2 ? kPlayerModel : 0);
      checkStatus(g_remix.DrawInstance(&blockerInfo), "DrawInstance(blocker)");
    }
    const remixapi_InstanceInfo playerInfo = makeShadowInstanceInfo(shadow.playerPanel, panelCenter(1, 1), 1.0f, kPlayerModel);
    checkStatus(g_remix.DrawInstance(&playerInfo), "DrawInstance(player panel)");
    for (const remixapi_LightHandle light : shadow.lights) {
      checkStatus(g_remix.DrawLightInstance(light), "DrawLightInstance");
    }
  }

  void destroyShadowScene(ShadowScene& shadow) {
    for (const remixapi_LightHandle light : shadow.lights) {
      checkStatus(g_remix.DestroyLight(light), "DestroyLight");
    }
    for (const remixapi_MeshHandle mesh : { shadow.wall, shadow.blocker, shadow.playerPanel }) {
      checkStatus(g_remix.DestroyMesh(mesh), "DestroyMesh(shadow scene)");
    }
    checkStatus(g_remix.DestroyMaterial(shadow.green), "DestroyMaterial(green)");
    checkStatus(g_remix.DestroyMaterial(shadow.diffuse), "DestroyMaterial(shadow diffuse)");
  }

  void createScene(Scene& scene, const std::wstring& texturePath) {
    acquireLayers(scene, writeLayerConf());

    // The bridge client returns success before the server's create fails.
    remixapi_TextureHandle missingTexture = nullptr;
    const std::wstring missingPath = exeDirectory() + L"missing_texture.dds";
    checkStatus(g_remix.CreateTextureFromFile(missingPath.c_str(), &missingTexture), "CreateTextureFromFile(missing file)");
    checkStatus(g_remix.DestroyTexture(missingTexture), "DestroyTexture(missing file)");

    if (g_defaultScene) {
      const remixapi_MaterialHandle diffuse = createDiffuseMaterial();
      scene.materials = { diffuse };
      scene.lit = createPanel(diffuse);
      scene.unlit = createPanel(diffuse);
      checkStatus(g_remix.DestroyMesh(createPanel(diffuse)), "DestroyMesh(same hash)");
      addLights(scene);
      createShadowScene(scene.shadow);
      return;
    }

    scene.patchedTexture = createTwoPartTextureFromMemory(0x7061746368);
    const remixapi_MaterialHandle patched = createEmissiveMaterial({ 1.0f, 1.0f, 1.0f }, scene.patchedTexture);
    const remixapi_MaterialHandle blue = createEmissiveMaterial({ 0.0f, 0.0f, 1.0f });
    const remixapi_MaterialHandle red = createEmissiveMaterial({ 1.0f, 0.0f, 0.0f });
    checkStatus(g_remix.CreateTextureFromFile(texturePath.c_str(), &scene.texture), "CreateTextureFromFile");
    checkStatus(g_remix.CreateTextureFromFile(texturePath.c_str(), &scene.sameFileTexture), "CreateTextureFromFile(same file)");
    scene.memoryTexture = createTwoPartTextureFromMemory(0x6D656D6F7279);
    const remixapi_MaterialHandle textured = createEmissiveMaterial({ 1.0f, 1.0f, 1.0f }, scene.texture);
    const remixapi_MaterialHandle memoryTextured = createEmissiveMaterial({ 1.0f, 1.0f, 1.0f }, scene.memoryTexture);
    scene.updatedMaterial = createEmissiveMaterial({ 1.0f, 0.0f, 0.0f });
    scene.recreatedMaterial = createEmissiveMaterial({ 0.0f, 1.0f, 0.0f });
    const remixapi_MaterialHandle diffuse = createDiffuseMaterial();
    scene.materials = { patched, blue, red, textured, memoryTextured, scene.updatedMaterial, diffuse };

    scene.retained = createPanel(patched);
    scene.moved = createPanel(blue);
    scene.removed = createPanel(red);
    scene.updatedMaterialPanel = createPanel(scene.updatedMaterial);
    scene.frameLocal = createPanel(textured, kRightHalfTexcoordBounds);
    scene.textured = createPanel(memoryTextured);
    scene.recreated = createPanel(scene.recreatedMaterial);
    scene.lit = createPanel(diffuse);
    scene.unlit = createPanel(diffuse);

    scene.instances.push_back(addInstance(scene.retained, panelCenter(0, 0)));
    // The moved instance starts out of view, and SceneInstanceUpdate moves it into place.
    scene.movedInstance = addInstance(scene.moved, { 100.0f, 0.0f, kPanelDistance });
    scene.instances.push_back(scene.movedInstance);
    scene.removedInstance = addInstance(scene.removed, panelCenter(2, 0));
    scene.instances.push_back(addInstance(scene.updatedMaterialPanel, panelCenter(0, 1)));
    scene.instances.push_back(addInstance(scene.textured, panelCenter(2, 1)));
    scene.recreatedInstance = addInstance(scene.recreated, panelCenter(2, 2));
    scene.instances.push_back(addInstance(scene.lit, panelCenter(0, 2)));
    scene.instances.push_back(addInstance(scene.unlit, panelCenter(1, 2)));

    addLights(scene);
  }

  void changeScene(Scene& scene) {
    // The second handle keeps the layer, so UV bounds looping stays enabled.
    checkStatus(g_remix.ReleaseConfigLayer(scene.layer), "ReleaseConfigLayer");
    scene.layer = nullptr;
    changeLights(scene);
    if (g_defaultScene) {
      return;
    }

    patchTextures(scene.patchedTexture, scene.memoryTexture, scene.texture);

    const remixapi_InstanceInfo movedInfo = makeInstanceInfo(scene.moved, panelCenter(1, 0));
    checkStatus(g_remix.SceneInstanceUpdate(scene.movedInstance, &movedInfo), "SceneInstanceUpdate");

    checkStatus(g_remix.SceneInstanceRemove(scene.removedInstance), "SceneInstanceRemove");
    scene.removedInstance = nullptr;

    remixapi_MaterialInfoOpaqueEXT opaque = makeOpaque({ 0.0f, 0.0f, 0.0f });
    remixapi_MaterialInfo info = makeMaterialInfo(opaque);
    info.emissiveColorConstant = { 0.0f, 1.0f, 0.0f };
    info.emissiveIntensity = 3.0f;
    checkStatus(g_remix.UpdateMaterial(scene.updatedMaterial, &info), "UpdateMaterial");

    checkStatus(g_remix.SceneInstanceRemove(scene.recreatedInstance), "SceneInstanceRemove(recreated)");
    checkStatus(g_remix.DestroyMesh(scene.recreated), "DestroyMesh(recreated)");
    checkStatus(g_remix.DestroyMaterial(scene.recreatedMaterial), "DestroyMaterial(recreated)");
    checkStatus(g_remix.DestroyTexture(scene.texture), "DestroyTexture");
    scene.texture = nullptr;
    scene.recreatedMaterial = createEmissiveMaterial({ 1.0f, 1.0f, 1.0f }, scene.sameFileTexture);
    scene.recreated = createPanel(scene.recreatedMaterial);
    scene.recreatedInstance = addInstance(scene.recreated, panelCenter(2, 2));
  }

  void drawApiFrame(Scene& scene) {
    if (g_defaultScene) {
      const remixapi_InstanceInfo lit = makeInstanceInfo(scene.lit, panelCenter(0, 2));
      checkStatus(g_remix.DrawInstance(&lit), "DrawInstance(lit)");
      const remixapi_InstanceInfo unlit = makeInstanceInfo(scene.unlit, panelCenter(1, 2));
      checkStatus(g_remix.DrawInstance(&unlit), "DrawInstance(unlit)");
      drawShadowScene(scene.shadow);
      return;
    }
    const remixapi_InstanceInfo frameLocal = makeInstanceInfo(scene.frameLocal, panelCenter(1, 1));
    checkStatus(g_remix.DrawInstance(&frameLocal), "DrawInstance");
  }

  void destroyScene(Scene& scene) {
    checkStatus(g_remix.ReleaseConfigLayer(scene.sameLayer), "ReleaseConfigLayer(same layer)");
    checkStatus(g_remix.SceneLightRemove(scene.light), "SceneLightRemove");
    if (g_defaultScene) {
      checkStatus(g_remix.DestroyMesh(scene.lit), "DestroyMesh(lit)");
      checkStatus(g_remix.DestroyMesh(scene.unlit), "DestroyMesh(unlit)");
      checkStatus(g_remix.DestroyMaterial(scene.materials[0]), "DestroyMaterial(diffuse)");
      destroyShadowScene(scene.shadow);
      return;
    }
    scene.instances.push_back(scene.recreatedInstance);
    for (const remixapi_SceneInstanceHandle instance : scene.instances) {
      checkStatus(g_remix.SceneInstanceRemove(instance), "SceneInstanceRemove");
    }
    for (const remixapi_MeshHandle mesh : { scene.retained, scene.moved, scene.removed, scene.updatedMaterialPanel,
                                            scene.frameLocal, scene.textured, scene.recreated, scene.lit, scene.unlit }) {
      checkStatus(g_remix.DestroyMesh(mesh), "DestroyMesh");
    }
    scene.materials.push_back(scene.recreatedMaterial);
    for (const remixapi_MaterialHandle material : scene.materials) {
      checkStatus(g_remix.DestroyMaterial(material), "DestroyMaterial");
    }
    checkStatus(g_remix.DestroyTexture(scene.sameFileTexture), "DestroyTexture(same file)");
    checkStatus(g_remix.DestroyTexture(scene.memoryTexture), "DestroyTexture(memory)");
    checkStatus(g_remix.DestroyTexture(scene.patchedTexture), "DestroyTexture(patched)");
  }

  // Draws one small triangle far away, which gives Remix the camera.
  void drawCameraTriangle(IDirect3DDevice9* pDevice) {
    const float vertices[] = { -40.0f, 30.0f, 90.0f,  -39.0f, 30.0f, 90.0f,  -40.0f, 29.0f, 90.0f };
    const D3DMATRIX world = identity();
    const D3DMATRIX view = identity();
    const D3DMATRIX projection = perspective();
    pDevice->SetTransform(D3DTS_WORLD, &world);
    pDevice->SetTransform(D3DTS_VIEW, &view);
    pDevice->SetTransform(D3DTS_PROJECTION, &projection);
    pDevice->SetFVF(D3DFVF_XYZ);
    pDevice->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, vertices, 3 * sizeof(float));
  }
}

int main() {
  g_defaultScene = GetEnvironmentVariableA("REMIX_TEST_DEFAULT_SCENE", nullptr, 0) != 0;
  const HWND hWnd = createWindow();
  if (hWnd == nullptr) {
    std::printf("FAILED: Could not create a window (error %lu).\n", GetLastError());
    return 1;
  }

  std::ofstream(".trex/bridge.conf", std::ios::app) << "serverChannelMemSize = " << kServerChannelBytes << '\n';
  const HMODULE hClient = loadBridgeClient();
  if (hClient == nullptr) {
    return 1;
  }
  const PFN_remixapi_InitializeLibrary pfnInitializeLibrary = getInitializeLibrary(hClient);
  const auto pfnDirect3DCreate9 = reinterpret_cast<PFN_Direct3DCreate9>(GetProcAddress(hClient, "Direct3DCreate9"));
  if (pfnInitializeLibrary == nullptr || pfnDirect3DCreate9 == nullptr) {
    logLine("FAILED: The bridge client does not export remixapi_InitializeLibrary and Direct3DCreate9.");
    return 1;
  }

  IDirect3D9* pD3D = pfnDirect3DCreate9(D3D_SDK_VERSION);
  if (pD3D == nullptr) {
    logLine("FAILED: Direct3DCreate9 returned null.");
    return 1;
  }

  remixapi_InitializeLibraryInfo initInfo = {};
  initInfo.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  initInfo.version = REMIXAPI_VERSION_MAKE(0, 7, 2);
  remixapi_Interface older = {};
  checkStatus(pfnInitializeLibrary(&initInfo, &older), "InitializeLibrary(0.7.2)");
  if (!older.CreateTextureFromMemory || older.UpdateTextureFromMemory) {
    logLine("FAILED: The client wrote the wrong number of pointers for 0.7.2.");
    return 1;
  }

  initInfo.version = REMIXAPI_VERSION_MAKE(0, 7, 3);
  older = {};
  checkStatus(pfnInitializeLibrary(&initInfo, &older), "InitializeLibrary(0.7.3)");
  if (!older.UpdateTextureFromMemory || older.GetConfigVariableResolved) {
    logLine("FAILED: The client wrote the wrong number of pointers for 0.7.3.");
    return 1;
  }

  initInfo.version = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR, REMIXAPI_VERSION_PATCH);
  const remixapi_ErrorCode initStatus = pfnInitializeLibrary(&initInfo, &g_remix);
  if (initStatus != REMIXAPI_ERROR_CODE_SUCCESS) {
    std::printf("FAILED: remixapi_InitializeLibrary returned %u.\n", static_cast<unsigned>(initStatus));
    return 1;
  }
  if (g_remix.SceneInstanceAdd == nullptr || g_remix.SceneInstanceUpdate == nullptr
      || g_remix.SceneInstanceRemove == nullptr || g_remix.UpdateMaterial == nullptr
      || g_remix.SceneLightAdd == nullptr || g_remix.SceneLightUpdate == nullptr || g_remix.SceneLightRemove == nullptr
      || g_remix.AcquireConfigLayer == nullptr || g_remix.SetConfigLayerBlending == nullptr || g_remix.ReleaseConfigLayer == nullptr
      || g_remix.GetConfigVariableResolved == nullptr || g_remix.SetConfigVariable == nullptr
      || g_remix.CreateTextureFromMemory == nullptr || g_remix.UpdateTextureFromMemory == nullptr) {
    logLine("FAILED: The bridge client does not expose the retained-instance, retained-light, config and texture functions.");
    return 1;
  }

  D3DPRESENT_PARAMETERS presentParams = {};
  presentParams.Windowed = TRUE;
  presentParams.SwapEffect = D3DSWAPEFFECT_DISCARD;
  presentParams.BackBufferFormat = D3DFMT_UNKNOWN;
  presentParams.BackBufferWidth = kWidth;
  presentParams.BackBufferHeight = kHeight;
  presentParams.hDeviceWindow = hWnd;
  presentParams.EnableAutoDepthStencil = TRUE;
  presentParams.AutoDepthStencilFormat = D3DFMT_D24S8;
  IDirect3DDevice9* pDevice = nullptr;
  const HRESULT createResult = pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd,
                                                  D3DCREATE_HARDWARE_VERTEXPROCESSING, &presentParams, &pDevice);
  if (FAILED(createResult)) {
    std::printf("FAILED: CreateDevice returned 0x%08lX.\n", static_cast<unsigned long>(createResult));
    return 1;
  }

  Scene scene;
  createScene(scene, writeHalvesTexture());

  for (int frame = 0; frame < kFrameCount; frame++) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    if (frame == kChangeFrame) {
      changeScene(scene);
    }
    pDevice->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
    pDevice->BeginScene();
    drawCameraTriangle(pDevice);
    drawApiFrame(scene);
    pDevice->EndScene();
    pDevice->Present(nullptr, nullptr, nullptr, nullptr);
  }

  checkResolvedValue();
  destroyScene(scene);
  pDevice->Release();
  pD3D->Release();
  DestroyWindow(hWnd);

  logLine(g_passed ? "PASSED" : "FAILED");
  return g_passed ? 0 : 1;
}

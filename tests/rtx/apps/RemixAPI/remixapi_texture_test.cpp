#include <remix/remix.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "procedural_textures.h"

namespace {

  std::unique_ptr<remix::Interface> g_remix;
  std::vector<remixapi_TextureHandle> g_textures;
  std::vector<remixapi_MaterialHandle> g_materials;
  std::vector<remixapi_MeshHandle> g_quads;
  remixapi_LightHandle g_sky = nullptr;

  // A nonzero 'rowPadding' adds that many bytes after each row, which the texture must not show.
  template<typename T>
  remixapi_TextureHandle createTexture(uint64_t hash, const std::vector<T>& pixels, uint32_t width, uint32_t height,
                                       remixapi_ImageFormat format, remixapi_TexturePurpose purpose, uint32_t rowPadding = 0) {
    const uint8_t* pixelData = reinterpret_cast<const uint8_t*>(pixels.data());
    const uint32_t rowBytes = static_cast<uint32_t>(pixels.size() * sizeof(T) / height);
    const uint32_t rowPitch = rowPadding != 0 ? rowBytes + rowPadding : 0;
    std::vector<uint8_t> paddedRows(static_cast<size_t>(rowPitch) * height, 0xFF);
    for (uint32_t y = 0; y < height && rowPitch != 0; y++) {
      memcpy(&paddedRows[static_cast<size_t>(y) * rowPitch], pixelData + static_cast<size_t>(y) * rowBytes, rowBytes);
    }

    const remixapi_TextureFromMemoryInfo info = {
      .sType = REMIXAPI_STRUCT_TYPE_TEXTURE_FROM_MEMORY_INFO,
      .pNext = nullptr,
      .hash = hash,
      .pixelData = rowPitch != 0 ? paddedRows.data() : pixelData,
      .width = width,
      .height = height,
      .format = format,
      .purpose = purpose,
      .rowPitch = rowPitch,
      .flags = 0,
    };
    auto result = g_remix->CreateTextureFromMemory(info);
    if (!result) {
      throw std::runtime_error("CreateTextureFromMemory() failed " + std::to_string(result.status()));
    }

    g_textures.push_back(result.value());
    return result.value();
  }

  // Packs RGBA float colors into the pixels of a format.
  std::vector<uint8_t> encodePixels(const std::vector<float>& colors, remixapi_ImageFormat format) {
    std::vector<uint8_t> pixels;
    const auto append = [&pixels](const auto& value) {
      const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&value);
      pixels.insert(pixels.end(), bytes, bytes + sizeof(value));
    };
    const auto toUnorm8 = [](float value) { return static_cast<uint8_t>(value * 255.0f + 0.5f); };

    for (size_t i = 0; i < colors.size(); i += 4) {
      const float* color = &colors[i];
      switch (format) {
      case REMIXAPI_IMAGE_FORMAT_BGRA8_UNORM:
        append(toUnorm8(color[2]));
        append(toUnorm8(color[1]));
        append(toUnorm8(color[0]));
        append(toUnorm8(color[3]));
        break;
      case REMIXAPI_IMAGE_FORMAT_R8_UNORM:
        append(toUnorm8(color[0]));
        break;
      case REMIXAPI_IMAGE_FORMAT_RG8_UNORM:
        append(toUnorm8(color[0]));
        append(toUnorm8(color[1]));
        break;
      case REMIXAPI_IMAGE_FORMAT_RGBA16_SFLOAT:
        for (int channel = 0; channel < 4; channel++) {
          append(procedural::toHalf(color[channel]));
        }
        break;
      case REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT:
        for (int channel = 0; channel < 4; channel++) {
          append(color[channel]);
        }
        break;
      case REMIXAPI_IMAGE_FORMAT_R32_SFLOAT:
        append(color[0]);
        break;
      default:
        throw std::runtime_error("encodePixels() does not support format " + std::to_string(format));
      }
    }
    return pixels;
  }

  remixapi_MaterialHandle createMaterial(const remix::MaterialInfo& info) {
    auto result = g_remix->CreateMaterial(info);
    if (!result) {
      throw std::runtime_error("CreateMaterial() failed " + std::to_string(result.status()));
    }

    g_materials.push_back(result.value());
    return result.value();
  }

  // Creates a square that faces the camera at the depth of the scene.
  void createQuadMesh(uint64_t hash, remixapi_MaterialHandle material, float centerX, float centerY, float halfSize) {
    constexpr float kDepth = 4.5f;
    const float left = centerX - halfSize;
    const float right = centerX + halfSize;
    const float bottom = centerY - halfSize;
    const float top = centerY + halfSize;
    remixapi_HardcodedVertex vertices[] = {
      { .position = { left, bottom, kDepth }, .normal = { 0.0f, 0.0f, -1.0f }, .texcoord = { 0.0f, 1.0f }, .color = 0xFFFFFFFF },
      { .position = { right, bottom, kDepth }, .normal = { 0.0f, 0.0f, -1.0f }, .texcoord = { 1.0f, 1.0f }, .color = 0xFFFFFFFF },
      { .position = { right, top, kDepth }, .normal = { 0.0f, 0.0f, -1.0f }, .texcoord = { 1.0f, 0.0f }, .color = 0xFFFFFFFF },
      { .position = { left, top, kDepth }, .normal = { 0.0f, 0.0f, -1.0f }, .texcoord = { 0.0f, 0.0f }, .color = 0xFFFFFFFF },
    };
    uint32_t indices[] = { 0, 1, 2, 0, 2, 3 };

    const remixapi_MeshInfoSurfaceTriangles surface = {
      .vertices_values = vertices,
      .vertices_count = std::size(vertices),
      .indices_values = indices,
      .indices_count = std::size(indices),
      .skinning_hasvalue = false,
      .skinning_value = {},
      .material = material,
    };
    const remixapi_MeshInfo meshInfo = {
      .sType = REMIXAPI_STRUCT_TYPE_MESH_INFO,
      .pNext = nullptr,
      .hash = hash,
      .surfaces_values = &surface,
      .surfaces_count = 1,
    };
    auto meshResult = g_remix->CreateMesh(meshInfo);
    if (!meshResult) {
      throw std::runtime_error("CreateMesh() failed " + std::to_string(meshResult.status()));
    }
    g_quads.push_back(meshResult.value());
  }

  // The quad shows the checkerboard with the normal map's crease and bulge above the heightmap's ridge.
  void createQuad() {
    std::vector<uint8_t> pixels;
    uint32_t width;
    uint32_t height;

    procedural::generateCheckerboard(pixels, width, height);
    const remixapi_TextureHandle albedo = createTexture(0xC4EC4E01, pixels, width, height, REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM, REMIXAPI_TEXTURE_PURPOSE_COLOR);
    procedural::generateBulgeNormalMap(pixels, width, height);
    const remixapi_TextureHandle normal = createTexture(0xB016E001, pixels, width, height, REMIXAPI_IMAGE_FORMAT_RGBA8_UNORM, REMIXAPI_TEXTURE_PURPOSE_NORMAL_OGL);
    procedural::generateRidgeHeightmap(pixels, width, height);
    // Three bytes of padding leave the R8 rows unaligned.
    const remixapi_TextureHandle heightmap = createTexture(0x41D6E001, pixels, width, height, REMIXAPI_IMAGE_FORMAT_R8_UNORM, REMIXAPI_TEXTURE_PURPOSE_HEIGHTMAP, 3);

    remix::MaterialInfoOpaqueEXT opaque;
    opaque.albedoConstant = { 1.0f, 1.0f, 1.0f };
    opaque.opacityConstant = 1.0f;
    opaque.roughnessConstant = 0.2f;
    opaque.displaceOut = 0.1f;
    opaque.set_heightTexture(heightmap);

    remix::MaterialInfo materialInfo;
    materialInfo.hash = 0x10;
    materialInfo.pNext = &opaque;
    // Nearest filtering keeps the checkerboard squares sharp.
    materialInfo.filterMode = 0;
    materialInfo.set_albedoTexture(albedo);
    materialInfo.set_normalTexture(normal);

    createQuadMesh(0x11, createMaterial(materialInfo), 0.0f, 0.0f, 2.0f);
  }

  // Smaller quads beside the first one show the same albedo in each other format, except the sRGB ones.
  // The left column holds the first three formats and the right column the rest, from top to bottom.
  void createFormatQuads() {
    constexpr remixapi_ImageFormat kFormats[] = {
      REMIXAPI_IMAGE_FORMAT_BGRA8_UNORM,
      REMIXAPI_IMAGE_FORMAT_R8_UNORM,
      REMIXAPI_IMAGE_FORMAT_RG8_UNORM,
      REMIXAPI_IMAGE_FORMAT_RGBA16_SFLOAT,
      REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT,
      REMIXAPI_IMAGE_FORMAT_R32_SFLOAT,
    };
    constexpr uint32_t kRows = 3;
    constexpr float kColumnX = 3.0f;
    constexpr float kRowSpacing = 1.75f;
    constexpr float kHalfSize = 0.7f;

    std::vector<float> colors;
    uint32_t width;
    uint32_t height;
    procedural::generateColorQuadrants(colors, width, height);

    for (uint32_t i = 0; i < std::size(kFormats); i++) {
      // The RGBA32F rows are padded by more than one row.
      const uint32_t rowPadding = kFormats[i] == REMIXAPI_IMAGE_FORMAT_RGBA32_SFLOAT ? width * 16 + 48 : 0;
      const remixapi_TextureHandle albedo = createTexture(0xF0A7E000 + i, encodePixels(colors, kFormats[i]), width, height, kFormats[i], REMIXAPI_TEXTURE_PURPOSE_COLOR, rowPadding);

      remix::MaterialInfoOpaqueEXT opaque;
      opaque.albedoConstant = { 1.0f, 1.0f, 1.0f };

      remix::MaterialInfo materialInfo;
      materialInfo.hash = 0x20 + i;
      materialInfo.pNext = &opaque;
      materialInfo.filterMode = 0;
      materialInfo.set_albedoTexture(albedo);

      const float x = i < kRows ? -kColumnX : kColumnX;
      const float y = kRowSpacing * (1.0f - static_cast<float>(i % kRows));
      createQuadMesh(0x30 + i, createMaterial(materialInfo), x, y, kHalfSize);
    }
  }

  // The sky is the only light, and it tests an RGBA16F texture outside of materials.
  void createSky() {
    std::vector<uint16_t> pixels;
    uint32_t width;
    uint32_t height;
    procedural::generateHdrSky(pixels, width, height);
    const remixapi_TextureHandle texture = createTexture(0x54D0E001, pixels, width, height, REMIXAPI_IMAGE_FORMAT_RGBA16_SFLOAT, REMIXAPI_TEXTURE_PURPOSE_COLOR);

    remix::LightInfoDomeEXT dome;
    dome.set_colorTexture(texture);
    // Swaps Y and Z, because the equirectangular sky is Y-up and Remix is Z-up.
    dome.transform = { {
      { 1.0f, 0.0f, 0.0f, 0.0f },
      { 0.0f, 0.0f, 1.0f, 0.0f },
      { 0.0f, 1.0f, 0.0f, 0.0f },
    } };

    remix::LightInfo info;
    info.pNext = &dome;
    info.hash = 0xD04E0001;
    info.radiance = { 1.0f, 1.0f, 1.0f };

    auto result = g_remix->CreateLight(info);
    if (!result) {
      throw std::runtime_error("CreateLight() failed " + std::to_string(result.status()));
    }
    g_sky = result.value();
  }

  void initialize(HWND hwnd) {
    const wchar_t* path = L"d3d9.dll";
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
      path = L"bin\\d3d9.dll";
    }

    auto interfaceResult = remix::lib::loadRemixDllAndInitialize(path);
    if (!interfaceResult) {
      throw std::runtime_error("loadRemixDllAndInitialize() failed " + std::to_string(interfaceResult.status()));
    }
    g_remix = std::make_unique<remix::Interface>(*interfaceResult);

    const remixapi_StartupInfo startupInfo = {
      .sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO,
      .pNext = nullptr,
      .hwnd = hwnd,
      .disableSrgbConversionForOutput = false,
      .forceNoVkSwapchain = false,
    };
    auto startupResult = g_remix->Startup(startupInfo);
    if (!startupResult) {
      throw std::runtime_error("Startup() failed " + std::to_string(startupResult.status()));
    }

    createQuad();
    createFormatQuads();
    createSky();
  }

  // Destroys the light, meshes and materials before the textures they use.
  void destroyScene() {
    g_remix->DestroyLight(g_sky);
    for (const remixapi_MeshHandle quad : g_quads) {
      g_remix->DestroyMesh(quad);
    }
    for (const remixapi_MaterialHandle material : g_materials) {
      g_remix->DestroyMaterial(material);
    }
    for (const remixapi_TextureHandle texture : g_textures) {
      g_remix->DestroyTexture(texture);
    }
  }

  void render(uint32_t width, uint32_t height) {
    remixapi_CameraInfoParameterizedEXT parameters = {
      .sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT,
      .pNext = nullptr,
      .position = { 0.0f, 0.0f, 0.0f },
      .forward = { 0.0f, 0.0f, 1.0f },
      .up = { 0.0f, 1.0f, 0.0f },
      .right = { 1.0f, 0.0f, 0.0f },
      .fovYInDegrees = 62.0f,
      .aspect = static_cast<float>(width) / static_cast<float>(height),
      .nearPlane = 0.1f,
      .farPlane = 100.0f,
    };
    const remixapi_CameraInfo cameraInfo = {
      .sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO,
      .pNext = &parameters,
    };

    auto cameraResult = g_remix->SetupCamera(cameraInfo);
    if (!cameraResult) {
      throw std::runtime_error("SetupCamera() failed " + std::to_string(cameraResult.status()));
    }

    for (const remixapi_MeshHandle quad : g_quads) {
      const remixapi_InstanceInfo instance = {
        .sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO,
        .pNext = nullptr,
        .categoryFlags = 0,
        .mesh = quad,
        .transform = { {
          { 1.0f, 0.0f, 0.0f, 0.0f },
          { 0.0f, 1.0f, 0.0f, 0.0f },
          { 0.0f, 0.0f, 1.0f, 0.0f },
        } },
        .doubleSided = true,
      };
      auto drawResult = g_remix->DrawInstance(instance);
      if (!drawResult) {
        throw std::runtime_error("DrawInstance() failed " + std::to_string(drawResult.status()));
      }
    }

    auto lightResult = g_remix->DrawLightInstance(g_sky);
    if (!lightResult) {
      throw std::runtime_error("DrawLightInstance() failed " + std::to_string(lightResult.status()));
    }

    auto presentResult = g_remix->Present();
    if (!presentResult) {
      throw std::runtime_error("Present() failed " + std::to_string(presentResult.status()));
    }
  }

  LRESULT WINAPI windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_DESTROY) {
      PostQuitMessage(0);
      return 0;
    }
    return DefWindowProc(hwnd, message, wParam, lParam);
  }

}

int main(int argc, char* argv[]) {
  // Zero or negative runs until closed. The test runner passes -1 for --doNotAutoTerminate.
  const int captureFrames = argc >= 2 ? std::atoi(argv[1]) : 0;
  const bool runUntilClosed = captureFrames <= 0;
  constexpr int kDrainFrames = 8;
  const int numFrames = runUntilClosed ? 0 : captureFrames + kDrainFrames;
  const WNDCLASSEX windowClass = {
    .cbSize = sizeof(WNDCLASSEX),
    .style = CS_CLASSDC,
    .lpfnWndProc = windowProc,
    .cbClsExtra = 0L,
    .cbWndExtra = 0L,
    .hInstance = GetModuleHandle(nullptr),
    .hIcon = nullptr,
    .hCursor = nullptr,
    .hbrBackground = nullptr,
    .lpszMenuName = nullptr,
    .lpszClassName = "Remix API Texture Test",
    .hIconSm = nullptr,
  };
  RegisterClassEx(&windowClass);

  constexpr DWORD kWindowStyle = WS_OVERLAPPEDWINDOW;
  RECT clientRect = { 0, 0, 900, 600 };
  AdjustWindowRect(&clientRect, kWindowStyle, false);
  HWND hwnd = CreateWindow(
    windowClass.lpszClassName,
    "Remix API Texture Test",
    kWindowStyle,
    CW_USEDEFAULT,
    CW_USEDEFAULT,
    clientRect.right - clientRect.left,
    clientRect.bottom - clientRect.top,
    GetDesktopWindow(),
    nullptr,
    windowClass.hInstance,
    nullptr);

  if (hwnd == nullptr) {
    UnregisterClass(windowClass.lpszClassName, windowClass.hInstance);
    return EXIT_FAILURE;
  }

  int exitCode = EXIT_SUCCESS;
  try {
    initialize(hwnd);
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    MSG message = {};
    int frameIndex = 0;
    while (message.message != WM_QUIT && (numFrames == 0 || frameIndex < numFrames)) {
      if (PeekMessage(&message, nullptr, 0U, 0U, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessage(&message);
      } else {
        RECT rect = {};
        GetClientRect(hwnd, &rect);
        const uint32_t width = static_cast<uint32_t>(std::max(0L, rect.right - rect.left));
        const uint32_t height = static_cast<uint32_t>(std::max(0L, rect.bottom - rect.top));
        render(width, height);
        frameIndex++;
      }
    }
    destroyScene();
  } catch (const std::exception& error) {
    std::printf("FAILED: %s\n", error.what());
    exitCode = EXIT_FAILURE;
  }

  if (g_remix) {
    const auto shutdownResult = remix::lib::shutdownAndUnloadRemixDll(*g_remix);
    if (!shutdownResult) {
      std::printf("FAILED: shutdownAndUnloadRemixDll() failed %d\n",
      static_cast<int>(shutdownResult.status()));
      exitCode = EXIT_FAILURE;
    }
    g_remix.reset();
  }

  UnregisterClass(windowClass.lpszClassName, windowClass.hInstance);

  return exitCode;
}

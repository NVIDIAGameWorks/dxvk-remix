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

// Checks the results of SceneLightAdd, SceneLightUpdate and SceneLightRemove when they are called on the runtime directly.
// Bridged calls always return success, so only this test sees the runtime's error codes.
// The calls only check their arguments and queue work, so the test never presents a frame.

#include <windows.h>
#include <d3d9.h>

#include <cstdio>
#include <filesystem>
#include <string>

#include <remix/remix_c.h>

namespace {
  remixapi_Interface g_remix = {};
  bool g_passed = true;

  void expect(const remixapi_ErrorCode actual, const remixapi_ErrorCode expected, const char* what) {
    if (actual != expected) {
      std::printf("FAILED: %s returned %d, expected %d.\n", what, static_cast<int>(actual), static_cast<int>(expected));
      g_passed = false;
    }
  }

  struct Light {
    remixapi_LightInfoSphereEXT sphere = {};
    remixapi_LightInfo info = {};

    Light() {
      sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
      sphere.radius = 0.5f;
      info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
      info.pNext = &sphere;
      info.radiance = { 10.0f, 10.0f, 10.0f };
    }
  };

  remixapi_SceneLightHandle add(const char* what) {
    Light light;
    remixapi_SceneLightHandle handle = nullptr;
    expect(g_remix.SceneLightAdd(&light.info, &handle), REMIXAPI_ERROR_CODE_SUCCESS, what);
    if (handle == nullptr) {
      std::printf("FAILED: %s returned a null handle.\n", what);
      g_passed = false;
    }
    return handle;
  }

  void checkWithoutDevice(const char* when) {
    Light light;
    remixapi_SceneLightHandle handle = nullptr;
    const remixapi_SceneLightHandle unknown = reinterpret_cast<remixapi_SceneLightHandle>(uintptr_t { 1 });
    const std::string prefix = std::string(when) + ": ";
    expect(g_remix.SceneLightAdd(&light.info, &handle), REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED, (prefix + "SceneLightAdd").c_str());
    expect(g_remix.SceneLightUpdate(unknown, &light.info), REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED, (prefix + "SceneLightUpdate").c_str());
    expect(g_remix.SceneLightRemove(unknown), REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED, (prefix + "SceneLightRemove").c_str());
  }

  void checkInvalidArguments() {
    Light light;
    remixapi_SceneLightHandle handle = nullptr;
    expect(g_remix.SceneLightAdd(nullptr, &handle), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightAdd(null info)");
    expect(g_remix.SceneLightAdd(&light.info, nullptr), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightAdd(null handle)");

    Light wrongType;
    wrongType.info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    expect(g_remix.SceneLightAdd(&wrongType.info, &handle), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightAdd(wrong sType)");

    remixapi_LightInfo noShape = light.info;
    noShape.pNext = nullptr;
    expect(g_remix.SceneLightAdd(&noShape, &handle), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightAdd(no light shape)");

    remixapi_LightInfoDomeEXT dome = {};
    dome.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT;
    remixapi_LightInfo domeInfo = light.info;
    domeInfo.pNext = &dome;
    expect(g_remix.SceneLightAdd(&domeInfo, &handle), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightAdd(dome light)");

    const remixapi_SceneLightHandle valid = add("SceneLightAdd");
    const remixapi_SceneLightHandle unknown = reinterpret_cast<remixapi_SceneLightHandle>(uintptr_t { 0xFFFFFFFF });
    expect(g_remix.SceneLightUpdate(nullptr, &light.info), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(null handle)");
    expect(g_remix.SceneLightUpdate(unknown, &light.info), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(unknown handle)");
    expect(g_remix.SceneLightUpdate(valid, nullptr), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(null info)");
    expect(g_remix.SceneLightUpdate(valid, &domeInfo), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(dome light)");
    expect(g_remix.SceneLightUpdate(valid, &noShape), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(no light shape)");
    expect(g_remix.SceneLightRemove(nullptr), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightRemove(null handle)");
    expect(g_remix.SceneLightRemove(unknown), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightRemove(unknown handle)");

    expect(g_remix.SceneLightUpdate(valid, &light.info), REMIXAPI_ERROR_CODE_SUCCESS, "SceneLightUpdate");
    expect(g_remix.SceneLightRemove(valid), REMIXAPI_ERROR_CODE_SUCCESS, "SceneLightRemove");
    expect(g_remix.SceneLightUpdate(valid, &light.info), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(removed handle)");
    expect(g_remix.SceneLightRemove(valid), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightRemove(removed handle)");
  }

  // Registering a device drops the handles of all earlier lights, even when the same device is registered again.
  void checkRegistration(IDirect3DDevice9Ex* pDevice) {
    Light light;
    const remixapi_SceneLightHandle before = add("SceneLightAdd(before registration)");
    expect(g_remix.dxvk_RegisterD3D9Device(pDevice), REMIXAPI_ERROR_CODE_SUCCESS, "dxvk_RegisterD3D9Device(again)");
    expect(g_remix.SceneLightUpdate(before, &light.info), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightUpdate(handle from before registration)");
    expect(g_remix.SceneLightRemove(before), REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "SceneLightRemove(handle from before registration)");

    const remixapi_SceneLightHandle after = add("SceneLightAdd(after registration)");
    if (after == before) {
      std::printf("FAILED: SceneLightAdd reused a handle from before the registration.\n");
      g_passed = false;
    }
    expect(g_remix.SceneLightRemove(after), REMIXAPI_ERROR_CODE_SUCCESS, "SceneLightRemove(handle from after registration)");
  }

  HWND createHiddenWindow() {
    WNDCLASSW windowClass = {};
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"RemixApiSceneLightsTest";
    RegisterClassW(&windowClass);
    return CreateWindowW(windowClass.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                         nullptr, nullptr, windowClass.hInstance, nullptr);
  }
}

int main(int argc, const char* argv[]) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::printf("FAILED: Expected the path of the runtime's d3d9.dll as argument.\n");
    return 1;
  }
  const std::wstring widePath = std::filesystem::path(argv[1]).wstring();
  remixapi_HMODULE remixDll = nullptr;
  const remixapi_ErrorCode initStatus = remixapi_lib_loadRemixDllAndInitialize(widePath.c_str(), &g_remix, &remixDll);
  if (initStatus != REMIXAPI_ERROR_CODE_SUCCESS) {
    std::printf("FAILED: remixapi_lib_loadRemixDllAndInitialize returned %d.\n", static_cast<int>(initStatus));
    return 1;
  }
  // A runtime older than 0.6.14 initializes successfully, but leaves these entry points null.
  if (!g_remix.SceneLightAdd || !g_remix.SceneLightUpdate || !g_remix.SceneLightRemove) {
    std::printf("FAILED: The runtime does not expose the retained-light functions.\n");
    return 1;
  }

  checkWithoutDevice("Before registration");

  const HWND hWnd = createHiddenWindow();
  IDirect3D9Ex* pD3D = nullptr;
  expect(g_remix.dxvk_CreateD3D9(false, &pD3D), REMIXAPI_ERROR_CODE_SUCCESS, "dxvk_CreateD3D9");
  D3DPRESENT_PARAMETERS presentParams = {};
  presentParams.Windowed = TRUE;
  presentParams.SwapEffect = D3DSWAPEFFECT_DISCARD;
  presentParams.hDeviceWindow = hWnd;
  IDirect3DDevice9Ex* pDevice = nullptr;
  if (hWnd == nullptr || pD3D == nullptr ||
      FAILED(pD3D->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd, D3DCREATE_HARDWARE_VERTEXPROCESSING,
                                  &presentParams, nullptr, &pDevice))) {
    std::printf("FAILED: Could not create a D3D9 device.\n");
    return 1;
  }
  expect(g_remix.dxvk_RegisterD3D9Device(pDevice), REMIXAPI_ERROR_CODE_SUCCESS, "dxvk_RegisterD3D9Device");

  checkInvalidArguments();
  checkRegistration(pDevice);

  // Shutdown releases the device and the D3D9 object.
  expect(g_remix.Shutdown(), REMIXAPI_ERROR_CODE_SUCCESS, "Shutdown");
  checkWithoutDevice("After Shutdown");
  DestroyWindow(hWnd);

  // The runtime is not unloaded, because FreeLibrary does not return after Shutdown.

  std::printf(g_passed ? "PASSED\n" : "FAILED\n");
  return g_passed ? 0 : 1;
}

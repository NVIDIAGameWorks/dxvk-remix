#pragma once
#include "../../../src/dxvk/dxvk_device.h"

// DxvkDevice destruction is split in two parts: DxvkObjects::onDestroy() releases the common objects,
// and then the DxvkDevice itself is destroyed.
// Tests that create a DxvkDevice do not run the first part, so the device can outlive main().
// Its pipeline compilation and NGX initialization threads then keep running during process exit.
// This can cause intermittent crashes.
// This helper runs both parts of the shutdown explicitly to keep unit tests stable.
//
// The device is shut down when the guard leaves scope, including on early returns and exceptions.
// First the pipeline compiler workers are stopped.
// Then DxvkObjects::onDestroy() releases the common objects, without which the device cannot be destroyed.
// It also waits for NGX initialization and shuts NGX down.
// Declare the guard right after the device is created. Objects declared after it are released first, so
// nothing else references the device when it is destroyed.
class DeviceGuard {
public:
  explicit DeviceGuard(dxvk::DxvkDevice* pDevice) : m_pDevice(pDevice) { }

  ~DeviceGuard() {
    m_pDevice->waitForIdle();
    m_pDevice->getCommon()->pipelineManager().stopWorkerThreads();
    m_pDevice->getCommon()->onDestroy();
  }

  DeviceGuard(const DeviceGuard&) = delete;
  DeviceGuard& operator=(const DeviceGuard&) = delete;

private:
  dxvk::DxvkDevice* m_pDevice;
};

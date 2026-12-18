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
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The C header refuses to compile for 32-bit targets, but the bridge client only needs its types.
#if _WIN64 != 1
#define REMIX_ALLOW_X86
#endif
#include <remix/remix_c.h>
#if _WIN64 != 1
#undef REMIX_ALLOW_X86
#endif

// Version rules of the Remix API, shared by the runtime, the bridge client and the unit tests.
// See documentation/RemixApiChangelog.md for the rules every API change follows.
namespace remixapi_version {

// Returns true when the runtime can serve a client built against clientVersion.
// While the major version is 0, any client with the same minor works, because patches only append.
// From 1.0 on, any client with an older or equal minor works.
constexpr bool isClientVersionCompatible(uint64_t clientVersion, uint64_t runtimeVersion) {
  if (REMIXAPI_VERSION_GET_MAJOR(clientVersion) != REMIXAPI_VERSION_GET_MAJOR(runtimeVersion)) {
    return false;
  }
  if (REMIXAPI_VERSION_GET_MAJOR(runtimeVersion) == 0) {
    return REMIXAPI_VERSION_GET_MINOR(clientVersion) == REMIXAPI_VERSION_GET_MINOR(runtimeVersion);
  }
  return REMIXAPI_VERSION_GET_MINOR(clientVersion) <= REMIXAPI_VERSION_GET_MINOR(runtimeVersion);
}

constexpr bool clientHasWaterDisturbanceFlags(uint64_t clientVersion) {
  return clientVersion >= REMIXAPI_VERSION_MAKE(0, 7, 6);
}

// Returns the size in bytes of the interface that a client of the given version allocates.
// Every version that appends a function pointer adds a branch here.
// A client newer than the runtime gets the runtime's whole interface, and the functions that the runtime lacks stay null.
constexpr size_t clientInterfaceSize(uint64_t clientVersion) {
  if (clientVersion < REMIXAPI_VERSION_MAKE(0, 7, 1)) {
    return offsetof(remixapi_Interface, AcquireConfigLayer);
  }
  if (clientVersion < REMIXAPI_VERSION_MAKE(0, 7, 2)) {
    return offsetof(remixapi_Interface, CreateTextureFromMemory);
  }
  if (clientVersion < REMIXAPI_VERSION_MAKE(0, 7, 3)) {
    return offsetof(remixapi_Interface, UpdateTextureFromMemory);
  }
  if (clientVersion < REMIXAPI_VERSION_MAKE(0, 7, 4)) {
    return offsetof(remixapi_Interface, GetConfigVariableResolved);
  }
  return sizeof(remixapi_Interface);
}

static_assert(sizeof(remixapi_Interface) == 39 * sizeof(void*), "Add a branch to clientInterfaceSize for the new interface");
static_assert(offsetof(remixapi_Interface, AcquireConfigLayer) == 33 * sizeof(void*), "0.7.0 clients allocate 33 function pointers");
static_assert(offsetof(remixapi_Interface, CreateTextureFromMemory) == 36 * sizeof(void*), "0.7.1 clients allocate 36 function pointers");
static_assert(offsetof(remixapi_Interface, UpdateTextureFromMemory) == 37 * sizeof(void*), "0.7.2 clients allocate 37 function pointers");
static_assert(offsetof(remixapi_Interface, GetConfigVariableResolved) == 38 * sizeof(void*), "0.7.3 clients allocate 38 function pointers");

// Writes only the part of the interface that the client's version knows.
inline void writeClientInterface(const remixapi_Interface& interf, uint64_t clientVersion, remixapi_Interface* pOut) {
  memcpy(pOut, &interf, clientInterfaceSize(clientVersion));
}

// Returns the light flags that a client of the given version set.
// Returns 0 for clients older than 0.7.5, whose struct has padding where the field is.
inline remixapi_LightInfoFlags clientLightInfoFlags(const remixapi_LightInfo& info, uint64_t clientVersion) {
  return clientVersion >= REMIXAPI_VERSION_MAKE(0, 7, 5) ? info.flags : 0;
}

}

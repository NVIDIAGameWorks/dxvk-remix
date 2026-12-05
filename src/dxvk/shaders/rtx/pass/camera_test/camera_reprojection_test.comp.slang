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

// Runs the primary hit's camera math as the geometry resolver does, for test_camera_reprojection_gpu.
// The linear view Z and motion follow projectVirtualHit, and the recovered distance follows
// geometryResolverApplyUnorderedDecalsCompacted.

#include "rtx/pass/camera_test/camera_reprojection_test.h"
#include "rtx/concept/camera/camera.slangh"

[[vk::binding(CAMERA_REPROJECTION_TEST_CAMERA)]]
ConstantBuffer<Camera> camera;

[[vk::binding(CAMERA_REPROJECTION_TEST_INPUTS)]]
StructuredBuffer<CameraReprojectionTestInput> Inputs;

[[vk::binding(CAMERA_REPROJECTION_TEST_OUTPUTS)]]
RWStructuredBuffer<CameraReprojectionTestOutput> Outputs;

[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint threadId : SV_DispatchThreadID)
{
  uint inputCount;
  uint stride;
  Inputs.GetDimensions(inputCount, stride);
  if (threadId >= inputCount)
  {
    return;
  }

  const CameraReprojectionTestInput input = Inputs[threadId];
  const ivec2 pixelCoordinate = ivec2(input.pixelX, input.pixelY);

  // The unjittered primary ray direction, as rayCreatePrimaryFromPixel(camera, pixelCoordinate, false) forms it.
  const vec3 direction = cameraPixelCoordinateToDirection(camera, pixelCoordinate, false).worldDirection;

  const vec3 translatedHitPosition = direction * input.hitDistance;
  const float linearViewZ = cameraTranslatedWorldPosToLinearViewZ(camera, translatedHitPosition);

  const vec2 ndc = cameraPixelCoordinateToNDC(camera, pixelCoordinate);
  const vec2 prevNDC = cameraTranslatedWorldPosToPrevNDC(camera, translatedHitPosition, input.motion);

  const float linearViewZPerDistance = mul(camera.translatedWorldToView, vec4(direction, 0.0f)).z;

  CameraReprojectionTestOutput output;
  output.direction = direction;
  output.linearViewZ = linearViewZ;
  output.screenSpaceMotion = cameraCalcMotionVectorPixel(camera, ndc, prevNDC);
  output.recoveredHitDistance = linearViewZ / linearViewZPerDistance;
  output.pad0 = 0;

  Outputs[threadId] = output;
}

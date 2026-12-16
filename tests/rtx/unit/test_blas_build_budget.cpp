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
#include <cstdint>
#include <iostream>
#include <vector>

#include "../../test_utils.h"
#include "../../../src/dxvk/rtx_render/rtx_blas_build_budget_planner.h"

namespace dxvk {
  // Note: Logger needed by some shared code used in this Unit Test.
  Logger Logger::s_instance("test_blas_build_budget.log");
}

namespace {
  using namespace dxvk::blas_budget;
  using Ids = std::vector<uint32_t>;

  constexpr uint64_t kMB = 1ull << 20;

  void check(bool condition, const char* message) {
    if (!condition) {
      throw dxvk::DxvkError(message);
    }
  }

  // A frame budget of 1000 triangles and 100 MB.
  Limits defaultLimits() {
    Limits limits {};
    limits.frameTriangles = 1000.0;
    limits.frameBytes = double(100 * kMB);
    return limits;
  }

  // A request with work of its own, keyed by its id.
  Request request(uint32_t id, uint32_t firstFrame, uint64_t triangles, uint64_t bytes = 1 * kMB) {
    return { id, firstFrame, { { 1000 + id, triangles, bytes } } };
  }

  Ids admittedIds(const Plan& plan) {
    Ids ids {};
    for (const Admission& admission : plan.admitted) {
      ids.push_back(admission.id);
    }
    return ids;
  }

  void testOldestFirstUntilALimitIsReached() {
    // The third oldest request reaches the triangle limit and is admitted too; the youngest waits.
    const Plan plan = planAdmissions({ request(0, 13, 400), request(1, 10, 400), request(2, 12, 400), request(3, 11, 400) }, defaultLimits());
    check(admittedIds(plan) == Ids { 1, 3, 2 }, "requests must be admitted oldest first until one reaches the triangle limit, that one included");
  }

  void testTiesGoToTheSmallerRequest() {
    const Plan plan = planAdmissions({ request(0, 10, 900), request(1, 10, 500), request(2, 10, 700) }, defaultLimits());
    check(admittedIds(plan) == Ids { 1, 2 }, "of requests from the same frame the smaller must go first");
  }

  void testNothingCostlyFollowsTheRequestThatReachesALimit() {
    // The second request reaches the limit, so the small younger one waits.
    const Plan plan = planAdmissions({ request(0, 10, 600), request(1, 11, 600), request(2, 12, 10) }, defaultLimits());
    check(admittedIds(plan) == Ids { 0, 1 }, "a younger request must not be admitted after a limit is reached");
  }

  void testDrawnRequestsGoFirst() {
    // An older request whose replacement was not drawn in the last frame waits behind a drawn one that reaches the limit.
    std::vector<Request> requests { request(0, 5, 3000), request(1, 10, 1200) };
    requests[0].absent = true;
    Plan plan = planAdmissions(requests, defaultLimits());
    check(admittedIds(plan) == Ids { 1 }, "a request drawn in the last frame must go before an older one that was not");

    // With budget left, the absent request is still admitted, so a replacement drawn every other frame gets its turn.
    requests[1] = request(1, 10, 300);
    plan = planAdmissions(requests, defaultLimits());
    check(admittedIds(plan) == Ids { 1, 0 }, "an absent request must be admitted while budget is left");
  }

  void testOversizedRequestIsAdmittedAlone() {
    Plan plan = planAdmissions({ request(0, 10, 3500), request(1, 11, 100) }, defaultLimits());
    check(admittedIds(plan) == Ids { 0 }, "a request over the frame budget must be admitted alone");

    // Nothing carries over to the next frame.
    plan = planAdmissions({ request(1, 11, 100) }, defaultLimits());
    check(admittedIds(plan) == Ids { 1 }, "an oversized admission must not delay the next frame's admissions");
  }

  void testOversizedByteCostIsAdmittedAlone() {
    const Plan plan = planAdmissions({ request(0, 10, 10, 300 * kMB), request(1, 11, 10, 1 * kMB) }, defaultLimits());
    check(admittedIds(plan) == Ids { 0 }, "a request over the memory budget must be admitted alone");
  }

  void testEveryPlanAdmitsACostlyRequest() {
    // Without any budget, the oldest costly request is still admitted, also after a request without cost.
    const Plan plan = planAdmissions({ request(1, 11, 100), request(0, 10, 100), request(2, 5, 0, 0) }, Limits {});
    check(admittedIds(plan) == Ids { 2, 0 }, "every plan must admit the oldest costly request");
  }

  void testFreeRequestsAreAlwaysAdmitted() {
    const Plan plan = planAdmissions({ request(0, 10, 1500), request(1, 11, 500), request(2, 20, 0, 0) }, defaultLimits());
    check(admittedIds(plan) == Ids { 0, 2 }, "a request without cost must be admitted after a limit is reached");
  }

  void testSmallRequestsFillOneFrame() {
    std::vector<Request> requests {};
    for (uint32_t id = 0; id < 20; ++id) {
      requests.push_back(request(id, id, 100));
    }
    const Plan plan = planAdmissions(requests, defaultLimits());
    check(plan.admitted.size() == 10, "small requests must be admitted until the frame budget is used up");
  }

  // Two requests that need the first build of the same geometry, and nothing else.
  std::vector<Request> sharedRequests() {
    const Cost sharedBuild { 7, 600, 10 * kMB };
    return { { 0, 10, { sharedBuild } }, { 1, 11, { sharedBuild } } };
  }

  void testWaitingRequestDoesNotMakeSharedWorkFree() {
    // An older request reaches the limit, so the first sharer waits, and the second must not take the shared build for free.
    std::vector<Request> requests = sharedRequests();
    requests.push_back(request(2, 5, 1200));
    const Plan plan = planAdmissions(requests, defaultLimits());
    check(admittedIds(plan) == Ids { 2 }, "a request must not get work for free that a waiting request needs");
  }

  void testSharedWorkIsPaidOnce() {
    const Plan plan = planAdmissions(sharedRequests(), defaultLimits());
    check(admittedIds(plan) == Ids { 0, 1 }, "requests that share work must be admitted together when the first one is");
    check(plan.admitted[0].paid.size() == 1 && plan.admitted[1].paid.empty(), "the first admission must pay for shared work");
  }

  void testCeilingOnUncompactedMemory() {
    // 80 MB already wait for compaction under a 100 MB ceiling, so the oldest request waits, and the small younger one with it.
    Limits limits = defaultLimits();
    limits.maxUncompactedBytes = 100 * kMB;
    limits.uncompactedBytes = 80 * kMB;
    Plan plan = planAdmissions({ request(0, 10, 100, 30 * kMB), request(1, 11, 100, 5 * kMB) }, limits);
    check(plan.admitted.empty(), "nothing costly must be admitted that would take the memory waiting for compaction over its ceiling");

    // With nothing waiting, requests are admitted while they fit under the ceiling.
    limits.uncompactedBytes = 0;
    plan = planAdmissions({ request(0, 10, 100, 40 * kMB), request(1, 11, 100, 40 * kMB), request(2, 12, 100, 40 * kMB) }, limits);
    check(admittedIds(plan) == Ids { 0, 1 }, "requests must be admitted while they fit under the ceiling");

    // A request over the ceiling is admitted alone once nothing waits for compaction.
    plan = planAdmissions({ request(0, 10, 100, 300 * kMB) }, limits);
    check(admittedIds(plan) == Ids { 0 }, "a request over the ceiling must be admitted when nothing waits for compaction");
    limits.uncompactedBytes = 1 * kMB;
    plan = planAdmissions({ request(0, 10, 100, 300 * kMB) }, limits);
    check(plan.admitted.empty(), "a request over the ceiling must wait while anything waits for compaction");
  }

  void testUncompactedLimitByGpuMemory() {
    constexpr uint64_t kGB = 1ull << 30;
    // A GPU reports a little more or less than its nominal size.
    check(uncompactedLimitBytes(8 * kGB - 300 * kMB) == 512 * kMB && uncompactedLimitBytes(8 * kGB + 512 * kMB) == 512 * kMB,
          "an 8 GB GPU must get the 8 GB ceiling");
    check(uncompactedLimitBytes(8 * kGB + 513 * kMB) == 1024 * kMB, "a GPU over 8.5 GB must get the next ceiling");
    check(uncompactedLimitBytes(32 * kGB) == 4 * kGB, "a GPU over 24 GB must get an eighth of its memory");
  }
}

int main() {
  try {
    testOldestFirstUntilALimitIsReached();
    testTiesGoToTheSmallerRequest();
    testNothingCostlyFollowsTheRequestThatReachesALimit();
    testDrawnRequestsGoFirst();
    testOversizedRequestIsAdmittedAlone();
    testOversizedByteCostIsAdmittedAlone();
    testEveryPlanAdmitsACostlyRequest();
    testFreeRequestsAreAlwaysAdmitted();
    testSmallRequestsFillOneFrame();
    testWaitingRequestDoesNotMakeSharedWorkFree();
    testSharedWorkIsPaidOnce();
    testCeilingOnUncompactedMemory();
    testUncompactedLimitByGpuMemory();
    std::cout << "All passed\n";
  } catch (const dxvk::DxvkError& error) {
    std::cerr << error.message() << std::endl;
    return 1;
  }

  return 0;
}

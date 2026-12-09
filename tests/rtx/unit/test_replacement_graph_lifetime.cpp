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
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>

#include "dxvk_context.h"
#include "dxvk_device.h"
#include "dxvk_instance.h"
#include "rtx_render/graph/rtx_graph_manager.h"
#include "rtx_render/rtx_instance_manager.h"
#include "rtx_render/rtx_option_layer.h"
#include "rtx_render/rtx_option_manager.h"
#include "rtx_render/rtx_scene_manager.h"
#include "../../../src/util/util_env.h"
#include "../../../src/util/util_filesys.h"

namespace dxvk {
  // File logging would initialize the mod search path before the test can isolate it.
  Logger Logger::s_instance("", LogLevel::None);

  static void require(bool condition, const char* pMessage) {
    if (!condition) {
      throw std::runtime_error(pMessage);
    }
  }

  static std::shared_ptr<const ReplacementBucket> makeGraphBucket(const char* pPrimPath, size_t graphIndex) {
    auto pBucket = std::make_shared<ReplacementBucket>();
    for (size_t i = 0; i < graphIndex; i++) {
      pBucket->replacements.emplace_back("/Skipped");
    }
    auto& entry = pBucket->replacements.emplace_back(pPrimPath);
    entry.type = AssetReplacement::eGraph;
    entry.graphState = std::make_shared<RtGraphState>();
    entry.graphState->topology = std::make_shared<RtGraphTopology>();
    entry.graphState->primPath = pPrimPath;
    return pBucket;
  }

  static GraphInstance* attachGraph(GraphManager& graphs, ReplacementInstance& replacement, size_t index) {
    require(index < replacement.prims.size(), "A graph must have a slot even when the replacement has no mesh root");
    auto* pGraph = graphs.addInstance({}, replacement.activeReplacements->replacements[index].graphState);
    require(pGraph != nullptr, "Failed to create the graph instance");
    pGraph->getPrimInstanceOwner().setReplacementInstance(&replacement, index, pGraph, PrimInstance::Type::Graph);
    require(replacement.prims[index].getGraph() == pGraph, "The replacement cannot discover its graph");
    return pGraph;
  }

  static void testGraphSubmission() {
    namespace fs = std::filesystem;
    struct TempDirectory {
      fs::path path = fs::temp_directory_path() / ("replacement-graph-" + std::to_string(GetCurrentProcessId()));
      TempDirectory() { require(fs::create_directory(path), "Could not create an isolated graph test directory"); }
      ~TempDirectory() { std::error_code error; fs::remove_all(path, error); }
    } temp;
    const auto mods = temp.path / "mods";
    const auto mod = mods / "graph";
    fs::create_directories(mod);
    const auto config = temp.path / "rtx.conf";
    {
      std::ofstream file(config);
      file << "rtx.enablePreservePath = True\n"
           << "rtx.initializer.asyncShaderPrewarming = False\n";
      require(file.good(), "Could not write the graph test configuration");
    }
    env::setEnvVar("DEFAULT_MODS_DIR", mods.string().c_str());
    env::setEnvVar("DXVK_RTX_CONFIG_FILE", config.string().c_str());
    env::setEnvVar("DXVK_ASYNC_ASSET_LOADING", "0");
    util::RtxFileSys::init(temp.path.string());

    const Rc<DxvkInstance> pInstance = new DxvkInstance;
    const auto pAdapter = pInstance->enumAdapters(0);
    require(pAdapter != nullptr, "No Vulkan adapter available for the graph submission regression");

    DrawCallState draw;
    auto& hashes = draw.modifyGeometryData().hashes;
    for (uint32_t i = 0; i < uint32_t(HashComponents::Count); ++i) {
      hashes[static_cast<HashComponents>(i)] = i + 1;
    }
    hashes.precombine();
    draw.modifyTransformData().objectToWorld[3].x = 10.f;
    draw.modifyTransformData().objectToView = draw.getTransformData().objectToWorld;
    draw.modifyCategoryFlags().set(InstanceCategories::IgnoreAntiCulling);
    const auto meshHash = draw.getHash(RtxOptions::geometryAssetHashRule());
    {
      std::ofstream file(mod / "mod.usda");
      file << "#usda 1.0\n"
           << "def Xform \"RootNode\" {\n"
           << "  def Scope \"meshes\" {\n"
           << "    def Xform \"mesh_" << std::hex << meshHash << "\" {\n"
           << "      custom int preserveOriginalDrawCall = 0\n";
      for (int i = 0; i < 2; ++i) {
        file << "      def Mesh \"Triangle" << i << "\" {\n"
             << "        double3 xformOp:translate = (" << i * 2 << ", 0, 0)\n"
             << "        uniform token[] xformOpOrder = [\"xformOp:translate\"]\n"
             << "        uniform token subdivisionScheme = \"none\"\n"
             << "        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n"
             << "        int[] faceVertexCounts = [3]\n"
             << "        int[] faceVertexIndices = [0, 1, 2]\n"
             << "      }\n";
      }
      file << "      def OmniGraph \"Graph\" {}\n"
           << "    }\n  }\n}\n";
      require(file.good(), "Could not write the graph test mod");
    }

    const auto pDevice = pAdapter->createDevice(pInstance, pAdapter->features());
    struct DeviceCleanup {
      DxvkObjects& objects;
      ~DeviceCleanup() { objects.onDestroy(); }
    } cleanup { *pDevice->getCommon() };
    auto ctx = pDevice->createContext();
    ctx->beginRecording(pDevice->createCommandList());
    auto& scene = pDevice->getCommon()->getSceneManager();
    require(scene.getAssetReplacer()->getReplacementsForMesh(meshHash) != nullptr,
            "The test mod did not publish its replacement bucket");
    auto& graphs = scene.getGraphManager();
    const auto& instances = graphs.getGraphInstances();
    const MaterialData visible;
    const MaterialData ignored(visible.getOpaqueMaterialData(), std::nullopt, true);
    const auto submit = [&](const MaterialData& material) -> const GraphInstance& {
      RtxOptionManager::clearDrawcallTranslationInvalid();
      scene.submitDrawState(ctx, draw, &material);
      require(instances.size() == 1, "Expected exactly one graph after the draw");
      return instances.begin()->second;
    };
    const auto submitRootless = [&]() {
      const auto& graph = submit(ignored);
      const auto& owner = graph.getPrimInstanceOwner();
      const auto* pReplacement = owner.getReplacementInstance();
      require(pReplacement != nullptr && pReplacement->root.getUntyped() == nullptr &&
              owner.getReplacementIndex() == 2 && pReplacement->prims.size() == 3 &&
              pReplacement->prims[2].getGraph() == &graph,
              "The rootless draw did not link its graph back from slot 2");
      return graph.getId();
    };
    const auto collect = [&] {
      for (uint32_t i = 0; i < std::max(1u, RtxOptions::numFramesToKeepInstances()); ++i) {
        pDevice->incrementPresentCount();
      }
      // Tracker GC tears down the replacement without bulk-clearing the graph manager.
      scene.garbageCollection(ctx);
      require(instances.empty(), "Tracker teardown left the graph alive");
    };
    const uint64_t originalId = submitRootless();
    pDevice->incrementPresentCount();
    require(submitRootless() == originalId, "Resubmitting the same draw recreated the graph");

    graphs.queueInstanceReset(originalId);
    graphs.update(ctx);
    pDevice->incrementPresentCount();
    require(submitRootless() != originalId, "Resubmitting a rootless draw did not recreate its reset graph");
    collect();

    const uint64_t rootlessId = submitRootless();

    pDevice->incrementPresentCount();
    const auto& graph = submit(visible);
    require(graph.getId() == rootlessId, "The first mesh discarded a graph that was already attached");
    const auto* pReplacement = graph.getPrimInstanceOwner().getReplacementInstance();
    require(pReplacement != nullptr && pReplacement->prims[2].getGraph() == &graph,
            "Root creation broke the graph's link to its slot");
    auto* pRoot = pReplacement->prims[0].getInstance();
    auto* pSibling = pReplacement->prims[1].getInstance();
    require(pRoot != nullptr && pSibling != nullptr && pReplacement->root.getInstance() == pRoot,
            "The first mesh did not become the root of both meshes");
    require(pRoot->surface.objectToWorld[3].x == 10.f && pSibling->surface.objectToWorld[3].x == 12.f,
            "The meshes did not inherit the draw transform and their local offsets");

    Matrix4 translation;
    translation[3].x = 3.f;
    pRoot->teleportWithHistory(translation);
    require(pRoot->surface.objectToWorld[3].x == 13.f && pSibling->surface.objectToWorld[3].x == 15.f,
            "Moving the root did not move its sibling");

    graphs.queueInstanceReset(rootlessId);
    graphs.update(ctx);
    require(instances.empty(), "Reset did not remove the graph");
    pDevice->incrementPresentCount();
    const uint64_t recreatedId = submit(visible).getId();
    require(recreatedId != rootlessId, "The first mesh update did not recover a graph reset");
    pDevice->incrementPresentCount();
    require(submit(visible).getId() == recreatedId && pRoot->surface.isPreservePath && pSibling->surface.isPreservePath,
            "The stable meshes did not return to preserve with their graph");

    ctx->flushCommandList();
    collect();
    scene.clear(ctx, false);
  }
}

int main(int argc, char** argv) try {
  using namespace dxvk;
  if (argc == 2 && std::string_view(argv[1]) == "--submit") {
    testGraphSubmission();
    return 0;
  }

  RtxOptionLayer::initializeSystemLayers();
  RtxOptionImpl::setInitialized(true);
  GraphManager graphs;
  const auto pOriginal = makeGraphBucket("/OriginalGraph", 1);
  const auto pUpdated = makeGraphBucket("/UpdatedGraph", 0);

  {
    ReplacementInstance replacement(ReplacementInstance::LookupKey {}, 1, 0);
    replacement.setup({}, pOriginal->replacements.size(), pOriginal);
    attachGraph(graphs, replacement, 1);

    replacement.setup({}, pUpdated->replacements.size(), pUpdated);
    require(graphs.getGraphInstances().empty(), "Swapping buckets left a graph attached to the old slots");
    attachGraph(graphs, replacement, 0);
  }

  require(graphs.getGraphInstances().empty(), "Destroying a rootless replacement left a graph alive");
  graphs.clear();
  return 0;
} catch (const dxvk::DxvkError& e) {
  std::cerr << e.message() << '\n';
  return 1;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}

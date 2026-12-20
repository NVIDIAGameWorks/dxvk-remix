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
// Subtractive blend equations adapted from Luma-Framework by Filippo Tarpini.
// See documentation/licenses/Luma-LICENSE.md.
#include <array>
#include <set>
#include <vector>

#include "rtx_subtractive_blend_shader.h"
#include "../../spirv/spirv_module.h"

namespace dxvk {
  namespace {
    using Instruction = std::vector<uint32_t>;

    Instruction words(const SpirvInstruction& instruction) {
      Instruction result(instruction.length());
      for (uint32_t i = 0; i < result.size(); ++i) {
        result[i] = instruction.arg(i);
      }
      return result;
    }

    void append(SpirvCodeBuffer& buffer, const Instruction& instruction) {
      for (uint32_t word : instruction) {
        buffer.putWord(word);
      }
    }

    bool startsDeclarations(spv::Op op) {
      return op >= spv::OpTypeVoid && op <= spv::OpTypeForwardPointer;
    }

    bool isAnnotation(const Instruction& instruction) {
      const auto op = spv::Op(instruction[0] & spv::OpCodeMask);
      return op == spv::OpDecorate || op == spv::OpMemberDecorate || op == spv::OpDecorationGroup ||
        op == spv::OpGroupDecorate || op == spv::OpGroupMemberDecorate;
    }

    // The logical sections of a SPIR-V module, in the order the specification requires them.
    enum Section : uint32_t {
      SectionCapabilities = 0,
      SectionExtensions,
      SectionExtInstImports,
      SectionMemoryModel,
      SectionEntryPoints,
      SectionExecutionModes,
      SectionDebugAndAnnotations,
      SectionDeclarations,
      SectionFunctions,
      SectionCount
    };
    using Sections = std::array<std::vector<Instruction>, SectionCount>;

    Sections splitSections(SpirvCodeBuffer& buffer) {
      Sections sections;
      bool declarations = false;
      bool functions = false;
      for (auto instruction : buffer) {
        const auto op = instruction.opCode();
        if (op == spv::OpFunction) {
          functions = true;
        }
        if (startsDeclarations(op)) {
          declarations = true;
        }
        Section section = SectionDebugAndAnnotations;
        if (functions) {
          section = SectionFunctions;
        } else if (declarations) {
          section = SectionDeclarations;
        } else if (op == spv::OpCapability) {
          section = SectionCapabilities;
        } else if (op == spv::OpExtension) {
          section = SectionExtensions;
        } else if (op == spv::OpExtInstImport) {
          section = SectionExtInstImports;
        } else if (op == spv::OpMemoryModel) {
          section = SectionMemoryModel;
        } else if (op == spv::OpEntryPoint) {
          section = SectionEntryPoints;
        } else if (op == spv::OpExecutionMode) {
          section = SectionExecutionModes;
        }
        sections[section].push_back(words(instruction));
      }
      return sections;
    }
  }

  SpirvCodeBuffer createSubtractiveBlendCode(
    SpirvCodeBuffer source,
    const VkPipelineColorBlendAttachmentState& blend,
    bool multisampled) {
    if (blend.srcColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR ||
        blend.dstColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR ||
        blend.srcAlphaBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR ||
        blend.dstAlphaBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR) {
      return {};
    }

    // Find the fragment entry point, its single color output and its fragment coordinate, if it declares one.
    // Shaders that write depth or the sample mask, or more than one color output, keep hardware blending.
    uint32_t entryPoint = 0;
    uint32_t colorOutput = 0;
    uint32_t fragCoord = 0;
    std::set<uint32_t> colorVariables;
    std::set<uint32_t> outputVariables;
    for (auto instruction : source) {
      if (instruction.opCode() == spv::OpEntryPoint) {
        if (entryPoint || instruction.arg(1) != spv::ExecutionModelFragment) {
          return {};
        }
        entryPoint = instruction.arg(2);
      }
      if (instruction.opCode() == spv::OpVariable && instruction.arg(3) == spv::StorageClassOutput) {
        outputVariables.insert(instruction.arg(2));
      }
      if (instruction.opCode() == spv::OpDecorate) {
        if (instruction.arg(2) == spv::DecorationLocation) {
          if (instruction.arg(3) == 0) {
            colorVariables.insert(instruction.arg(1));
          } else if (outputVariables.count(instruction.arg(1))) {
            return {};
          }
        }
        if (instruction.arg(2) == spv::DecorationBuiltIn) {
          if (instruction.arg(3) == spv::BuiltInFragCoord) {
            fragCoord = instruction.arg(1);
          }
          if (instruction.arg(3) == spv::BuiltInFragDepth || instruction.arg(3) == spv::BuiltInSampleMask) {
            return {};
          }
        }
      }
      if (instruction.opCode() == spv::OpExecutionMode &&
          (instruction.arg(2) == spv::ExecutionModeDepthReplacing ||
           instruction.arg(2) == spv::ExecutionModePostDepthCoverage)) {
        return {};
      }
    }
    for (uint32_t variable : outputVariables) {
      if (!colorVariables.count(variable) || colorOutput) {
        return {};
      }
      colorOutput = variable;
    }
    if (!entryPoint || !colorOutput) {
      return {};
    }

    // The module imports the source's declarations, so every existing type, constant and resource ID stays valid.
    SpirvModule module(source);
    const uint32_t floatType = module.defFloatType(32);
    const uint32_t intType = module.defIntType(32, 1);
    const uint32_t float4Type = module.defVectorType(floatType, 4);
    const uint32_t int2Type = module.defVectorType(intType, 2);
    const uint32_t wrapperEntry = module.allocateId();
    module.enableExtension("SPV_EXT_fragment_shader_interlock");
    module.enableCapability(multisampled ? spv::CapabilityFragmentShaderSampleInterlockEXT : spv::CapabilityFragmentShaderPixelInterlockEXT);
    module.setExecutionMode(wrapperEntry, multisampled ? spv::ExecutionModeSampleInterlockOrderedEXT : spv::ExecutionModePixelInterlockOrderedEXT);
    module.setExecutionMode(wrapperEntry, spv::ExecutionModeEarlyFragmentTests);

    std::vector<uint32_t> newInterfaces;
    if (!fragCoord) {
      fragCoord = module.newVar(module.defPointerType(float4Type, spv::StorageClassInput), spv::StorageClassInput);
      module.decorateBuiltIn(fragCoord, spv::BuiltInFragCoord);
      newInterfaces.push_back(fragCoord);
    }
    uint32_t sampleId = 0;
    if (multisampled) {
      module.enableCapability(spv::CapabilitySampleRateShading);
      module.enableCapability(spv::CapabilityStorageImageMultisample);
      sampleId = module.newVar(module.defPointerType(intType, spv::StorageClassInput), spv::StorageClassInput);
      module.decorateBuiltIn(sampleId, spv::BuiltInSampleId);
      module.decorate(sampleId, spv::DecorationFlat);
      newInterfaces.push_back(sampleId);
    }
    const uint32_t imageType = module.defImageType(floatType, spv::Dim2D, 0, 0, multisampled, 2, spv::ImageFormatRgba16f);
    const uint32_t image = module.newVar(module.defPointerType(imageType, spv::StorageClassUniformConstant), spv::StorageClassUniformConstant);
    module.decorateDescriptorSet(image, 0);
    module.decorateBinding(image, kSubtractiveBlendImageSlot);
    module.decorate(image, spv::DecorationCoherent);
    const uint32_t constantsType = module.defStructTypeUnique(1, &float4Type);
    module.decorateBlock(constantsType);
    module.memberDecorateOffset(constantsType, 0, 0);
    const uint32_t constants = module.newVar(module.defPointerType(constantsType, spv::StorageClassUniform), spv::StorageClassUniform);
    module.decorateDescriptorSet(constants, 0);
    module.decorateBinding(constants, kSubtractiveBlendConstantsSlot);
    // SPIR-V 1.4 lists every global the entry point uses in its interface.
    if (source.data()[1] >= spvVersion(1, 4)) {
      newInterfaces.push_back(image);
      newInterfaces.push_back(constants);
    }

    // The wrapper calls the original entry point, then blends its color output into the storage image inside the
    // interlock. The blend follows the fixed-function equation, with the clamps an 8-bit target would apply.
    module.functionBegin(module.defVoidType(), wrapperEntry,
      module.defFunctionType(module.defVoidType(), 0, nullptr), spv::FunctionControlMaskNone);
    module.opLabel(module.allocateId());
    module.opFunctionCall(module.defVoidType(), entryPoint, 0, nullptr);
    const uint32_t zero = module.constvec4f32(0, 0, 0, 0);
    const uint32_t one = module.constvec4f32(1, 1, 1, 1);
    const uint32_t alphaIndex = 3;
    auto channel = [&](uint32_t value, uint32_t index) {
      return module.opCompositeExtract(floatType, value, 1, &index);
    };
    auto splat = [&](uint32_t value) {
      const uint32_t parts[] = { value, value, value, value };
      return module.opCompositeConstruct(float4Type, 4, parts);
    };
    const uint32_t originalColor = module.opLoad(float4Type, colorOutput);
    uint32_t sourceColor = module.opFMax(float4Type, originalColor, zero);
    sourceColor = module.opCompositeInsert(float4Type,
      module.opFClamp(floatType, channel(originalColor, alphaIndex), module.constf32(0), module.constf32(1)), sourceColor, 1, &alphaIndex);
    const uint32_t position = module.opLoad(float4Type, fragCoord);
    const uint32_t pixelParts[] = { module.opConvertFtoS(intType, channel(position, 0)), module.opConvertFtoS(intType, channel(position, 1)) };
    const uint32_t pixel = module.opCompositeConstruct(int2Type, 2, pixelParts);
    const uint32_t memberZero = module.constu32(0);
    const uint32_t constantPtr = module.opAccessChain(module.defPointerType(float4Type, spv::StorageClassUniform), constants, 1, &memberZero);
    const uint32_t blendConstant = module.opLoad(float4Type, constantPtr);
    const uint32_t storageImage = module.opLoad(imageType, image);
    SpirvImageOperands operands;
    if (multisampled) {
      operands.flags = spv::ImageOperandsSampleMask;
      operands.sSampleId = module.opLoad(intType, sampleId);
    }

    module.opBeginInvocationInterlock();
    const uint32_t destinationColor = module.opImageRead(float4Type, storageImage, pixel, operands);
    auto factor = [&](VkBlendFactor value) -> uint32_t {
      switch (value) {
      case VK_BLEND_FACTOR_ZERO:
        return zero;
      case VK_BLEND_FACTOR_ONE:
        return one;
      case VK_BLEND_FACTOR_SRC_COLOR:
        return sourceColor;
      case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
        return module.opFSub(float4Type, one, sourceColor);
      case VK_BLEND_FACTOR_DST_COLOR:
        return destinationColor;
      case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
        return module.opFSub(float4Type, one, destinationColor);
      case VK_BLEND_FACTOR_SRC_ALPHA:
        return splat(channel(sourceColor, alphaIndex));
      case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
        return module.opFSub(float4Type, one, splat(channel(sourceColor, alphaIndex)));
      case VK_BLEND_FACTOR_DST_ALPHA:
        return splat(channel(destinationColor, alphaIndex));
      case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
        return module.opFSub(float4Type, one, splat(channel(destinationColor, alphaIndex)));
      case VK_BLEND_FACTOR_CONSTANT_COLOR:
        return blendConstant;
      case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
        return module.opFSub(float4Type, one, blendConstant);
      case VK_BLEND_FACTOR_CONSTANT_ALPHA:
        return splat(channel(blendConstant, alphaIndex));
      case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
        return module.opFSub(float4Type, one, splat(channel(blendConstant, alphaIndex)));
      case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: {
        const uint32_t alpha = module.opFMin(floatType, channel(sourceColor, alphaIndex),
          module.opFSub(floatType, module.constf32(1), channel(destinationColor, alphaIndex)));
        const uint32_t parts[] = { alpha, alpha, alpha, module.constf32(1) };
        return module.opCompositeConstruct(float4Type, 4, parts);
      }
      default:
        return zero;
      }
    };
    auto equation = [&](VkBlendOp op, VkBlendFactor sourceFactor, VkBlendFactor destinationFactor) {
      if (op == VK_BLEND_OP_MIN) {
        return module.opFMin(float4Type, sourceColor, destinationColor);
      }
      if (op == VK_BLEND_OP_MAX) {
        return module.opFMax(float4Type, sourceColor, destinationColor);
      }
      const uint32_t sourceTerm = module.opFMul(float4Type, sourceColor, factor(sourceFactor));
      const uint32_t destinationTerm = module.opFMul(float4Type, destinationColor, factor(destinationFactor));
      if (op == VK_BLEND_OP_SUBTRACT) {
        return module.opFSub(float4Type, sourceTerm, destinationTerm);
      }
      if (op == VK_BLEND_OP_REVERSE_SUBTRACT) {
        return module.opFSub(float4Type, destinationTerm, sourceTerm);
      }
      return module.opFAdd(float4Type, sourceTerm, destinationTerm);
    };
    uint32_t result = equation(blend.colorBlendOp, blend.srcColorBlendFactor, blend.dstColorBlendFactor);
    const uint32_t alphaResult = equation(blend.alphaBlendOp, blend.srcAlphaBlendFactor, blend.dstAlphaBlendFactor);
    // RGB may not drop below the existing background's negative values, and alpha stays within 0 to 1.
    result = module.opFMax(float4Type, result, module.opFMin(float4Type, destinationColor, zero));
    result = module.opCompositeInsert(float4Type,
      module.opFClamp(floatType, channel(alphaResult, alphaIndex), module.constf32(0), module.constf32(1)), result, 1, &alphaIndex);
    std::array<uint32_t, 4> components;
    for (uint32_t c = 0; c < 4; ++c) {
      components[c] = channel(blend.colorWriteMask & (1u << c) ? result : destinationColor, c);
    }
    result = module.opCompositeConstruct(float4Type, 4, components.data());
    module.opImageWrite(storageImage, pixel, result, operands);
    module.opEndInvocationInterlock();
    module.opReturn();
    module.functionEnd();

    // Merge the source module and the additions section by section. Declarations come from the additions alone,
    // because the module already holds the source's. Debug records precede annotations within their shared section.
    SpirvCodeBuffer addition = module.compile();
    Sections originalSections = splitSections(source);
    Sections addedSections = splitSections(addition);
    SpirvCodeBuffer resultCode;
    resultCode.putHeader(source.data()[1], addition.data()[3]);
    for (uint32_t section = 0; section < SectionCount; ++section) {
      if (section == SectionDeclarations) {
        for (const auto& instruction : addedSections[section]) {
          append(resultCode, instruction);
        }
        continue;
      }
      if (section == SectionDebugAndAnnotations) {
        for (bool annotations : { false, true }) {
          for (const auto* sections : { &originalSections, &addedSections }) {
            for (const auto& instruction : (*sections)[section]) {
              if (isAnnotation(instruction) == annotations) {
                append(resultCode, instruction);
              }
            }
          }
        }
        continue;
      }
      std::set<Instruction> emitted;
      for (const auto* sections : { &originalSections, &addedSections }) {
        for (auto instruction : (*sections)[section]) {
          // The entry point and its execution modes move to the wrapper, which also declares the new interfaces.
          if (section == SectionEntryPoints) {
            instruction[2] = wrapperEntry;
            instruction.insert(instruction.end(), newInterfaces.begin(), newInterfaces.end());
            instruction[0] = uint32_t(instruction.size() << spv::WordCountShift) | spv::OpEntryPoint;
          }
          if (section == SectionExecutionModes && instruction[1] == entryPoint) {
            instruction[1] = wrapperEntry;
          }
          if (section < SectionDebugAndAnnotations && !emitted.insert(instruction).second) {
            continue;
          }
          append(resultCode, instruction);
        }
      }
    }
    return resultCode;
  }
}

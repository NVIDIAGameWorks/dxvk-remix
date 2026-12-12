# C++ Coding Style Guide

This document outlines our project's C++ code formatting standards, commenting styles, memory management practices, and other essential guidelines. Adhering to these will help maintain the quality and consistency of our codebase.  For shader code guidelines and information, please refer to [this](src/dxvk/shaders/rtx/README.md) specific document.

## Code Formatting Guidelines

### Indentation and Spacing

- **Indentation**: Use 2 spaces for indentation, not tabs.
- **Spaces**:
  - Include a space after control statements like `if`, `for`, `while`, etc.
  - Use spaces around operators (`=`, `+`, `-`, `*`, `/`) and after commas.

  ```cpp
  if (x == 5) {
    x += 1;
  }
  ```
  

### Naming Conventions

- **Member Variables**: Prefix member variables with `m_`.
- **Pointers**: Prefix pointers with `p`.
- **Variables and Namespaces**: and functions: camelCase
- **Constants**: `k` prefix and camelCase, i.e. `kConstantName`
-  **Macros and defines**: UPPER_CASE
- **Class and struct names**: PascalCase
- **Functions**: Prefer a short **verb + object** name that matches vocabulary in the same subsystem (e.g. `registerCamera`, `mergeInstanceHeuristics`). Do not spell out mechanics (which container, per-frame reset); put that in a comment on the definition or call site.
- **Getters**: Name a function that only returns a value with `get`, as in `getBlockPixelCount`. That includes a stored value, a constant, or one of several constants chosen by a flag or a compile-time switch. Reserve `calculate` for functions that compute their result with more than a simple return.

  ```cpp
  class Example {
    int m_value;     // Member variable
    int* m_pPointer;  // Pointer to an integer
    const int MAX_ITER = 1;
    void someFunc(const int* pInput) {
      int currentIter = 0;
      // do something
    }
  };
  ```

### Braces `{}` Usage

- **Functions, Classes, Control Structures, Namespaces**: Place the opening brace on the same line.

  ```cpp
  void function() {
    // function body
  }

  if (condition) {
    // if body
  } else {
    // else body
  }

  class ClassName {
    // class body
  };

  namespace nameSpace {
    // namespace content
  }
  ```

### Conditions

- **Truthiness Checks**: Test an integer flag by referencing the variable on its own rather than comparing it against zero or casting it to `bool`. This applies to every condition, including ternaries, in C++ and in Slang, including `uint` flags in shader constant buffers.

  ```cpp
  // Good
  if (flag) {
    // ...
  }

  // Bad
  if (flag != 0) {
    // ...
  }
  value = bool(flag) ? a : b;
  ```

  Comparisons against a value other than zero, and bit tests such as `(flags & kSomeBit) != 0`, are unaffected.

- **Bool to Integer Conversions**: In C++, when a `bool` becomes an integer of value 1 or 0, convert it implicitly. This covers assignments, such as `uint` flags in shader constant buffer argument structs, initializations and return values. The conversion already yields 1 or 0, so a ternary is redundant.

  ```cpp
  // Good
  args.enableFeature = Options::enableFeature();
  return usesBlocks && halfResolution;

  // Bad
  args.enableFeature = Options::enableFeature() ? 1u : 0u;
  return usesBlocks && halfResolution ? 1u : 0u;
  ```

- **Modes**: Represent a setting with several named values as an `enum class`, and compare it against the enumerators, never against integer literals. When shaders read it, declare the enum in the shared C++/Slang header, as `SparseRenderingMode` is in `sparse_rendering.h`.

  ```cpp
  // Good
  if (args.leanPassMode == LeanPassMode::RotatePerBlock) {
    // ...
  }

  // Bad
  if (args.leanPassMode == 2) {
    // ...
  }
  ```

- **Subject First**: Put the subject (the variable being tested) on the left of the operator.

  ```cpp
  // Good
  if (pData == nullptr) {
    // ...
  }

  // Bad
  if (nullptr == pData) {
    // ...
  }
  ```

- **Long Ternaries**: When a ternary expression is complex or long, put the condition on the first line and the `?` and `:` branches on the two lines that follow, each indented one level. Short ternaries stay on one line.

  ```cpp
  // Good
  const Resources::Resource& worldPosition = useCurrentFrame
    ? rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal()
    : rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal();

  const float scale = isActive ? rate : 1.0f;

  // Bad
  const Resources::Resource& worldPosition = useCurrentFrame ? rtOutput.getCurrentPrimaryWorldPositionWorldTriangleNormal() : rtOutput.getPreviousPrimaryWorldPositionWorldTriangleNormal();
  ```

### Headers and Includes

- **Location**: Place includes at the start of the file, after the copyright header and `#pragma once`. Do not place them partway through the code.
- **Ordering**: Standard libraries first, followed by third-party libraries, and then local project headers.
- **Separation**: Separate each group with a blank line.

  ```cpp
  #include <vector>
  #include <string>

  #include "third_party/library.h"

  #include "local/header.h"
  ```

### Macro Definitions

- **Location**: Place macro definitions at the top of the file, after `#pragma once`.

  ```cpp
  #pragma once

  #define PI 3.14159
  ```

## Commenting Styles

- **Inline Comments**: Use `//` for short, explanatory comments at the end of a line.

  ```cpp
  int x = 5; // Initialize x to 5
  ```

- **Above-line Comments**: Place descriptive comments above the code block they describe.

  ```cpp
  // Calculate the square of x
  int square(int num) {
    return num * num;
  }
  ```

- **Wording**: Write comments as proper sentences. Keep them concise, but not at the cost of complete sentences. Do not join clauses with semicolons, and do not use noun-phrase fragments, `Label: fragment` prefixes, or shorthand that leaves the reader to guess what is meant. A comment directly above or next to the function, variable or member it describes may leave that subject implied.

  ```cpp
  // Good
  // Holds the previous frame's depth, which is read at reprojected coordinates, so it stays at full resolution.
  Resource m_previousDepth;

  // Bad
  // Previous depth; read at reprojected coords, so full res.
  Resource m_previousDepth;
  ```

- **Simple Sentences**: Keep each sentence simple enough to read in one pass. A sentence with one simple condition or subordinate clause is fine. When a sentence stacks several conditions, qualifiers or clauses, or its one clause is itself complex, split it into shorter sentences.

  ```cpp
  // Good
  // Compacts a BLAS once its compacted size is known and the frame's budget allows.

  // Bad
  // Copy a BLAS whose compacted size is known while the frame has copied less than its budget (0: no limit). The rest waits for a later frame.
  ```

- **Alternate Results**: When a comment lists alternate results or cases, give each its own sentence on its own line, like a list.

  ```cpp
  // Good
  // Returns the texture's index in the bindless table.
  // Returns BINDING_INDEX_INVALID when the texture is not loaded.
  // Returns the fallback texture's index while the texture is still streaming in.

  // Bad
  // Returns the texture's index in the bindless table, or BINDING_INDEX_INVALID when the texture is not loaded, and
  // otherwise the fallback texture's index.
  ```

- **Group Comments**: When a comment describes a group of declarations or statements inside a longer run of code, put an empty line above the comment and below the group, so it is clear where the comment's scope ends.

  ```cpp
  const VkExtent3D& getDownscaleDimensions() const { return m_downscaledExtent; }

  // These report whether the RTXDI gradient resources exist and whether the current options need them.
  bool areRtxdiGradientResourcesAllocated() const { return m_rtxdiGradientResourcesAllocated; }
  bool needsRtxdiGradientResources() const;

  bool areRtxdiIlluminanceResourcesAllocated() const { return m_rtxdiIlluminanceResourcesAllocated; }
  ```

- **Line Breaks**: Break comment lines at natural places whenever possible: after a period, after a comma, or where an idea is finished. Do not end a line with the first word or two of a new sentence, and never leave a single word of a sentence or clause on its own line or at the start of the next one. Prefer pulling the word up onto the previous line, even if it runs a few characters past the usual width. If that is too long, break earlier at the start of the clause.

  ```cpp
  // Good
  // Skips pixels whose primary ray missed, because a miss stores no surface.
  // Callers that already hold the hit distance pass it in.

  // Bad
  // Skips pixels whose primary ray missed, because a miss stores no surface. Callers
  // that already hold the hit distance pass it
  // in.
  ```

- **Block Comments**: Use `/* */` for detailed explanations or temporarily commenting out code.

  ```cpp
  /*
  This function calculates the square of a number.
  It is used in the context of energy calculations.
  */
  int square(int num) {
    return num * num;
  }
  ```

## Memory Allocation

- **Smart Pointers**: Use smart pointers for managing dynamic memory.

  ```cpp
  std::unique_ptr<int> ptr = std::make_unique<int>(10);
  std::shared_ptr<int> ptr = std::make_shared<int>(10);
  ```
  
- **Ref Counted Smart Pointers for GPU resources**: Use ref counted pointers for all GPU allocations

  ```cpp
  Rc<DxvkImage> pImage = new DxvkImage(...);
  ```
  
- **STL Containers**: Utilize STL containers which manage memory automatically for dynamic arrays.

  ```cpp
  std::vector<int> numbers;
  numbers.push_back(1);
  numbers.push_back(2);
  ```
  
- **Last Resort**: Use primitive memory management functions.
  ```cpp
  uint8_t* pData = new uint8_t[4];
  delete [] pData;
  ```

## Profiling

- **CPU Profiling Macros**: Use macros to measure the performance of critical sections.

  ```cpp
  void someExpensiveFunction() {
    ScopedCpuProfileZone(); // Automatically profiles the duration of someExpensiveFunction()
    // process data here
  }
  ```
  
- **GPU Profiling Macros**: Use macros to measure the performance of *all* GPU workloads

  ```cpp
  void someExpensiveGpuWork() {
    ScopedGpuProfileZone(ctx, "someExpensiveGpuWork"); // Automatically profiles the duration of someExpensiveGpuWork on the GPU
    dispatchComputeShader();
  }
  ```
  
## Changes to Upstream-Derived DXVK Code

- **Scope**: Use NV-DXVK start/end blocks to mark Remix changes to upstream-derived DXVK code. This depends on the code's origin, not its directory. Mark every new change to upstream-derived code, including short changes, includes and declarations, even where older changes nearby are unmarked.

- **Origin**: Check whether the file comes from the original DXVK project or a vendored library. Use the upstream source and file history when its origin is unclear. Files written for Remix, such as `src/d3d9/d3d9_rtx.cpp`, do not use NV-DXVK start/end blocks, wherever they are in the tree. An NVIDIA-only copyright header is a clue, not proof of Remix ownership: upstream-derived `src/d3d9/d3d9_device.cpp` and the vendored ImGui Win32 backend also have one.

- **Existing blocks**: Keep changes inside an existing enclosing block without nesting another pair. If a change immediately next to a block belongs to the same divergence, extend that block and update its description as needed. Use a separate block for an unrelated change. Do not extend a block across unrelated upstream code just to combine regions.

- **Scoped mixed-code conventions**:
  - **Profiling instrumentation**: Keep standalone profiling macro calls unmarked where that is the local convention, as with `ScopedCpuProfileZone()` calls in `src/d3d9/d3d9_device.cpp`. This exception covers the profiling calls only, not surrounding logic, includes or declarations.
  - **Application defaults**: Add or update entries in `g_appDefaults` in `src/util/config/config.cpp` without NV-DXVK start/end blocks. Follow the table's existing game comments and entry layout, as in the HL2 engine entry. Changes to configuration logic outside the table still use blocks.
  - These exceptions apply only to the named instrumentation and table entries, not to other unmarked changes nearby.

- **Vendored libraries**: Preserve the library's code style and use its established divergence-marker convention. For example, vendored ImGui code in `src/dxvk/imgui/imgui_impl_win32.cpp` uses NV-DXVK start/end blocks for Remix changes, such as the `DeltaTime` clamp. Use that convention for new changes to vendored ImGui code, rather than treating it as Remix-owned code.

- **Block syntax**:

  ```cpp
  // NV-DXVK start: Diverging DXVK change to add new function
  void newDxvkFunctionality() {
    // code change here
  }
  // NV-DXVK end
  ```

## RTX Options
- **Regenerate Markdown**: Run RTX Remix app with `DXVK_DOCUMENTATION_WRITE_RTX_OPTIONS_MD=1`. The RtxOptions.md will be generated in the working directory.
- **Adding New Options**: Add new rtx options within respective feature class, rather than piling them in rtx_options.h
- **Categorize Options**: Add category to the string name: i.e. antiCulling -> `RTX_OPTION("rtx.antiCulling", float, fovScale, "It does ....")`. This makes it easier to see what the setting corresponds to as well as it keeps the members of a category enumerated together in .md doc since it's alphabetically sorted.
- **Example**: Full example of dedicated struct to make string and in-code references match
  ```cpp
  inline static struct BakedTerrain {
    friend class ImGUI; // <-- we want to modify these values directly.

    RTX_OPTION("rtx.bakedTerrain", bool, enable, true, "Enables runtime terrain baking.");

    static struct Cascade {
      friend class ImGUI; // <-- we want to modify these values directly.

      RTX_OPTION("rtx.bakedTerrain.cascade", float, width, 32.f, "Width of a cascade plane [game units].");
      RTX_OPTION("rtx.bakedTerrain.cascade", uint32_t, levels, 1, "Number of cascade levels.");
    } cascade;
  } bakedTerrain;
  ```

- Consider adding more explanation to what XYZ is instead of just  "Enables XYZ"  for `RTX_OPTION("rtx.xyz", bool, enable, false, "Enables XYZ.");`  There's still value in "Enables XYZ" in the .md doc, but it could be more helpful. Not everyone knows what XYZ is.
- It's more clear to read "Enables XYZ" than "Enable XYZ" for a description of a toggle/checkbox.
- **Audience**: Write descriptions so that modders and game developers can understand them. Start with what the option does and what it changes for the user, such as quality, performance, memory or stutters. Technical details that engine engineers need may follow, but keep them brief. Internal implementation details belong in code comments.

  ```cpp
  // Good
  RTX_OPTION("rtx.staticBlas", bool, enable, true, "Builds the ray tracing data of large unchanging meshes only once, and stores it compactly. This lowers memory use and avoids stutters when such meshes come into view.");

  // Bad
  RTX_OPTION("rtx.staticBlas", bool, enable, true, "Gives each static mesh its own BLAS, built with PREFER_FAST_TRACE and compacted. A skinned one is refit instead of compacted.");
  ```
- Use `RTX_ENV_VAR` instead of `DXVK_ENV_VAR` for env var strings relating to RTX.
- Enumerate enums with their value and any string they are called out with in the GUI in description as applicable, i.e. `0: First Option, 1: Second Option, ...`
- The value is helpful for values written in .md or in rtx.conf, since the string won't be read/wrote there
- Be cautious of string formatting within descriptions so that it's compatible with both tooltips and .md output
- Keep descriptions concise (since they appear as tooltips) but informative

## Testing

- **Unit Tests**: Add unit tests for new core functionality.


By following these guidelines, we ensure that our codebase remains clean, efficient, and easy to maintain. Thank you for contributing to our project!

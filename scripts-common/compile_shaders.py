
import argparse
import multiprocessing
import os
import re
import signal
import string
import subprocess
import sys
import time
import threading
import zlib
import ctypes
import depfile

report_lock = threading.Lock()
task_lock = threading.Lock()
terminate = False

def sigint_handler(signal, frame):
    global terminate
    terminate = True

signal.signal(signal.SIGINT, sigint_handler)

parser = argparse.ArgumentParser(description='Compiles DXVK-RT shaders.')
parser.add_argument('-glslang', required=True, type=str, dest='glslang')
parser.add_argument('-slangc', required=True, type=str, dest='slangc')
parser.add_argument('-spirvtools', required=True, type=str, dest='spirvtools')
parser.add_argument('-input', required=False, type=str, dest='input', default='.')
parser.add_argument('-I', '-include', action='append', type=str, dest='includes', default=[])
parser.add_argument('-output', required=True, type=str, dest='output')
parser.add_argument('-force', action='store_true', dest='force')
parser.add_argument('-parallel', action='store_true', dest='parallel')
parser.add_argument('-binary', action='store_true', dest='binary')
parser.add_argument('-debug', action='store_true', dest='debug')
parser.add_argument('-debuginfo', action='store_true', dest='debuginfo')
parser.add_argument('-minify', nargs='?', const=0, default=None, type=int, choices=[0, 1], dest='minify',
                    help='Run spirv-opt on compiled shaders. 0: strips the debug info and optimizes ids for compression (default), 1: additionally applies -O optimization passes.')
parser.add_argument('-package', required=False, type=str, dest='package', default=None,
                    help='Packs all compiled .spv shaders and compresses the result into a package at this path.')
parser.add_argument('-blobcompress', required=False, type=str, dest='blobcompress', default=None,
                    help='Path to shader_blob_compress tool, used to compress the package.')
parser.add_argument('-packageheader', required=False, type=str, dest='packageheader', default=None,
                    help='Path of the generated header describing the package. Defaults to rtx_shaders.h in the output directory.')
args = parser.parse_args()

# The build declares this header as an output of the shader compile target, so it has to be written exactly where the
# build expects it. Without a path the header lands next to the compiled shaders, which is only useful for manual runs.
packageHeaderPath = os.path.abspath(args.packageheader if args.packageheader else os.path.join(args.output, 'rtx_shaders.h'))

# Minification strips debug info, so it is disabled for debug builds.
if args.debug:
    args.minify = None

# Debug info is a separate additional compilation pass. Disable packaged shaders.
if args.debuginfo:
    args.minify = None
    args.package = None
    args.blobcompress = None
    args.packageheader = None

# Set to True to generate Slang repro file when compiling shaders
generateSlangRepro = False

includePaths = ' '.join([f'-I{path}' for path in args.includes])
slangDll = os.path.join(os.path.dirname(args.slangc), 'slang.dll')

spirvOpt = os.path.join(args.spirvtools, 'spirv-opt')

# Flags for spirv-opt, which shrinks the SPIR-V produced by glslang or slang before it is written to the final output.
# The optimization pass list lives in spirv-opt.cfg next to this script. This list is collected from -O passes with some
# passes removed to make the final result stable on all supported architectures.
spirvOptConfig = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'spirv-opt.cfg')
useOptConfig = args.minify == 1
if useOptConfig and not os.path.isfile(spirvOptConfig):
    sys.exit(f'Error: spirv-opt config not found at {spirvOptConfig}')

spirvOptConfigFlag = f'-Oconfig="{spirvOptConfig}"' if useOptConfig else ''
spirvOptFlags = f' --target-env=vulkan1.2 --scalar-block-layout {spirvOptConfigFlag} --cfg-cleanup --unify-const --remove-duplicates --eliminate-dead-const --canonicalize-ids --strip-nonsemantic'

tools = [args.glslang, args.slangc, slangDll, __file__]
if args.minify is not None:
    if useOptConfig:
        tools.append(spirvOptConfig)
    tools.append(spirvOpt + ('.exe' if os.name == 'nt' else ''))
newestTool = max([os.path.getmtime(x) for x in tools])

# Note: -Os (Optimize Size) used here as while one might typically expect optimizing for size to comprimise speed optimizations,
# the glslang optimizer actually just enables more optimizations when this option is specified, meaning it is probably good to enable
# always (assuming that data wouldn't help the actual driver compiler at least, and we've observed it to make a slight speedup overall):
# https://github.com/KhronosGroup/glslang/blob/master/SPIRV/SpvTools.cpp#L213
glslangFlags = '--quiet --target-env vulkan1.2 -Os'

# Note: Debug is used for Debug and DebugOptimized currently, so it does not disable optimizations persay
# (as otherwise -Od should be passed and be mutually exclusive with -Os), just means to generate debug info.
if args.debug:
    glslangFlags += ' -g'

# Full debug info with embedded source for profilers. The output is too large to embed as C headers, so use it with -binary.
if args.debuginfo:
    glslangFlags += ' -gVS'
slangDebugFlags = '-g3 ' if args.debuginfo else ''

os.makedirs(args.output, exist_ok = True)

# The generated headers are empty with a package and hold the SPIR-V arrays without one,
# so they are discarded when package mode changes.
# Binary-only runs without a package do not generate headers and share the output directory,
# so they neither read nor update the mode.
def invalidateGeneratedHeaders():
    if args.binary and not args.package:
        return

    mode = 'package' if args.package else 'headers'
    modePath = os.path.join(args.output, '.header_mode')
    previousMode = None
    if os.path.exists(modePath):
        with open(modePath, 'r') as file:
            previousMode = file.read().strip()
    if previousMode == mode:
        return

    for name in os.listdir(args.output):
        stem, extension = os.path.splitext(name)
        isShaderHeader = extension == '.h' and os.path.exists(os.path.join(args.output, stem + '.spv'))
        if isShaderHeader or name == 'rtx_shaders.h':
            os.remove(os.path.join(args.output, name))
    if os.path.exists(packageHeaderPath):
        os.remove(packageHeaderPath)
    with open(modePath, 'w') as file:
        file.write(mode + '\n')

invalidateGeneratedHeaders()

def printFromThread(what):
    report_lock.acquire()
    print(what)
    report_lock.release()


class Task:
    outputs = []
    inputs = []
    commands = []
    customName = None

    def needsBuild(self):
        if args.force:
            return True

        mostRecentInput = None
        for input in self.inputs:
            if os.path.exists(input):
                inputTime = os.path.getmtime(input)
                if mostRecentInput is None:
                    mostRecentInput = inputTime
                else:
                    mostRecentInput = max(mostRecentInput, inputTime)
            else:
                return True

        oldestOutput = None
        for output in self.outputs:
            if os.path.exists(output):
                outputTime = os.path.getmtime(output)
                if oldestOutput is None:
                    oldestOutput = outputTime
                else:
                    oldestOutput = min(oldestOutput, outputTime)
            else:
                return True

        if mostRecentInput is None or oldestOutput is None:
            return True

        # Force rebuilds when a compiler or this script changes
        mostRecentInput = max(mostRecentInput, newestTool)

        return mostRecentInput > oldestOutput

    def build(self):
        allCommandOutputs = ''
        commandName = ''

        for command in self.commands:
            #print(command)
            timeStart = time.time()

            if callable(command):
                # In-process steps return (exit code, output) and are named after the function.
                returnCode, combinedOutput = command()
                commandName = command.__name__
            else:
                process = subprocess.Popen(command, shell = True, stdout = subprocess.PIPE, stderr = subprocess.PIPE)
                out, err = process.communicate()
                returnCode = process.returncode
                commandName = os.path.basename(command.split(' ')[0])
                combinedOutput = (out + err).decode("utf-8").strip()

            duration = time.time() - timeStart
            printFromThread(f'[{duration:5.2f}s] {commandName}: {self.getName()}')

            if len(combinedOutput):
                if len(allCommandOutputs):
                    allCommandOutputs += '\n'
                allCommandOutputs += combinedOutput

            if returnCode != 0:
                # Convert the process exit code from uint32 to int32
                exitCode = ctypes.c_long(returnCode).value
                return (exitCode, allCommandOutputs, commandName)

        return (0, allCommandOutputs, commandName)


    def getName(self):
        if self.customName is not None:
            return self.customName
        if len(self.inputs):
            return os.path.basename(self.inputs[0])
        if len(self.outputs):
            return os.path.basename(self.outputs[0])
        return "<UnknownTask>"

def runTasks(tasks):
    global terminate
    while True:
        if terminate:
            break

        task = None

        task_lock.acquire()
        tasksLeft = len(tasks)
        if tasksLeft > 0:
            task = tasks[0]
            del tasks[0]
        task_lock.release()

        if task is None:
            break

        # Inputs of dependent tasks may be produced by earlier ones, so the check happens here.
        if not task.needsBuild():
            continue

        # Workaround for occasional crashes of slangc.exe on the build farm
        # Not necessary anymore
        maxAttempts = 1
        for attempt in range(maxAttempts):
            try:
                exitCode, output, lastCommand = task.build()
            except:
                terminate = True
                raise

            if len(output):
                printFromThread(f'\n{lastCommand} output for {task.getName()}:\n{output}')

            elif exitCode != 0:
                printFromThread(f'\n{lastCommand} exited with code {exitCode} and no output for {task.getName()}, possibly crashed (attempt {attempt+1}/{maxAttempts}).')

                if (exitCode == 1) and (attempt < maxAttempts - 1):
                    continue
            break

        if exitCode != 0:
            terminate = True

def getShaderName(inputFile):
    return os.path.splitext(os.path.basename(inputFile))[0]


def createBasicTask(inputFile, destFile, targetName, depFile):
    task = Task()
    try:
        lines = open(depFile, 'r').readlines()
        task.inputs = depfile.parse(lines, targetName)
    except:
        task.inputs = []
    task.outputs = [destFile, depFile]
    return task

def createGlslangTask(inputFile):
    shaderName = getShaderName(inputFile)
    destExtension = '.spv' if args.binary else '.h'
    destFile = os.path.join(args.output, shaderName + destExtension)
    headerFile = os.path.join(args.output, shaderName + '.h')
    depFile = os.path.join(args.output, shaderName + ".d")
    spvFile = os.path.join(args.output, shaderName + '.spv')

    task = createBasicTask(inputFile, destFile, spvFile, depFile)

    # NOTE: rebuild shader if its SPV file or header is missing
    for output in [spvFile, headerFile]:
        if (output != headerFile or not args.binary or args.package) and output not in task.outputs:
            task.outputs.append(output)

    task.commands = [
        f'{args.glslang} {glslangFlags} {includePaths} -V -o {spvFile} --depfile {depFile} {inputFile}'
    ]

    if args.minify is not None:
        task.commands.append(f'{spirvOpt} {spirvOptFlags} {spvFile} -o {spvFile}')

    # With a package the shaders are loaded from it, so the headers are left empty.
    if args.package:
        script_dir = os.path.dirname(os.path.realpath(__file__))
        shader_xxd = os.path.join(script_dir, 'shader_xxd.py')
        task.commands.append(f'"{sys.executable}" {shader_xxd} --empty -i {spvFile} -o {headerFile}')
    elif not args.binary:
        script_dir = os.path.dirname(os.path.realpath(__file__))
        shader_xxd = os.path.join(script_dir, 'shader_xxd.py')
        task.commands.append(f'"{sys.executable}" {shader_xxd} -i {spvFile} -o {headerFile}')

    return task

def createSlangTask(inputFile, variantSpec):
    # Ensure slang runs validation
    os.environ['SLANG_RUN_SPIRV_VALIDATION'] = '1'

    inputName, inputType = os.path.splitext(getShaderName(inputFile))
    variantName, variantType = os.path.splitext(variantSpec[0])

    variantDefines = ' '.join([f'-D{x}' for x in variantSpec[1:]])
    destFile = os.path.join(args.output, variantName + ".spv")
    headerFile = os.path.join(args.output, variantName + ".h")
    depFile = os.path.join(args.output, variantName + ".d")

    # Create task to resolve dep file for the compiler output (.spv)
    task = createBasicTask(inputFile, destFile, destFile, depFile)

    if variantName != inputName:
        task.customName = f'{os.path.basename(inputFile)} ({variantName})'

    command1 = f'{args.slangc} -entry main -target spirv -zero-initialize -emit-spirv-directly -verbose-paths {includePaths} ' \
            + f'-depfile {depFile} {inputFile} -D__SLANG__ {variantDefines} ' \
            + f'-matrix-layout-column-major ' \
            + f'-Wno-30081 ' \
            + slangDebugFlags

    # Add SER capability only for variants that use Shader Execution Reordering
    if 'RT_SHADER_EXECUTION_REORDERING' in variantSpec:
        command1 += f'-capability spvShaderInvocationReorderNV '

    # Force scalar block layout in shaders - buffers are required to be aligned as such by Neural Radiance Cache
    command1 += f'-fvk-use-scalar-layout '

    if generateSlangRepro:
      reproFile = os.path.join(args.output, variantName + ".slangRepro")
      command1 += f'-dump-repro {reproFile}'

    command1 += f'-o {destFile}'

    task.commands = [command1]

    if args.minify is not None:
        task.commands.append(f'{spirvOpt} {spirvOptFlags} {destFile} -o {destFile}')

    # -binary switch just writes the SPV binary, unless a package is requested, which needs (empty) headers.
    if not args.binary or args.package:
        # NOTE: rebuild shader if its generated header is missing
        task.outputs.append(headerFile)

        # Command to convert SPV into c array header, or into an empty header when packaging
        script_dir = os.path.dirname(os.path.realpath(__file__))
        shader_xxd = os.path.join(script_dir, 'shader_xxd.py')
        emptyFlag = '--empty ' if args.package else ''
        task.commands.append(f'"{sys.executable}" {shader_xxd} {emptyFlag}-i {destFile} -o {headerFile}')

    return task

# Read the shader variant specifications from the source code.
# The specifications must follow this pattern:
#    //!variant <name1> <defines...>
#    //!>       <defines-continued...>
# The defines can be all specified on the first line or split into multiple lines.
# Defines with values are supported, just use the NAME=VALUE syntax.
# After all variants are declared, a closing statement must be used:
#    //!end-variants
#
# The function returns a list of variantSpec items, where each item is [name, define1, define2...]
# An empty result means there was an error parsing the specifications.
#
# For example, if a shader my_shader.slang has these two variants:
#    //!variant my_shader_a.comp MY_CONST=0
#    //!variant my_shader_b.rgen MY_CONST=1
#    //!end-variants
# Then two outputs will be produced after the script finishes:
#    my_shader_a.comp -> my_shader_a.h with `const uint32_t my_shader_a[]`
#    my_shader_b.rgen -> my_shader_b.h with `const uint32_t my_shader_b[]`
#
# Matrix declarations are also supported for passes with cross-product variants.
# Use a matrix when a shader has independent feature dimensions and spelling out
# every `//!variant` line would be noisy or easy to desynchronize from C++.
#
# The matrix starts with `//!variant-matrix <base-name>`. The base name is the
# prefix used for generated shader names and for the companion
# `<base-name>_variants.h` header.
#
# `//!> common <defines...>` appends defines to every generated variant. Common
# lines are useful for shader-wide mode defines that should not affect naming.
#
# `//!> axis <axis-name> <suffix> <defines...>` declares one selectable value on
# an axis. Every axis value is combined with every value from the other axes.
# The axis name is used only for generated constants and X-macro parameters.
# The suffix contributes to the generated shader name, and may also override the
# shader stage by including a shader extension such as `.comp`, `.rgen`, or
# `.rchit`.
#
# A suffix of `-` means "no name suffix and no shader stage override". This is
# typically used for the default value of an axis, for example a feature-off
# value that should keep the shorter base shader name.
#
# `//!> order <axis-name...>` fixes the order used for generated names, X-macro
# parameters, and the emitted axis constants. If omitted, axes are emitted in
# declaration order.
#
# Matrix variants can still use `//!>` continuation lines. A continuation line
# extends the previous `common` or `axis` declaration with more defines.
#
# Each generated variant receives all common defines plus the defines from one
# value on each axis. If no axis suffix gives a shader extension, the input
# file extension is used as the shader stage.
#    //!variant-matrix my_shader
#    //!> common COMMON_DEFINE
#    //!> axis mode rayquery.comp USE_RAYQUERY
#    //!> axis mode raygen.rgen RAY_PIPELINE
#    //!> axis feature -
#    //!> axis feature debug ENABLE_DEBUG=1
#    //!> order mode feature
#    //!end-variants
# This expands to:
#    my_shader_rayquery.comp COMMON_DEFINE USE_RAYQUERY
#    my_shader_rayquery_debug.comp COMMON_DEFINE USE_RAYQUERY ENABLE_DEBUG=1
#    my_shader_raygen.rgen COMMON_DEFINE RAY_PIPELINE
#    my_shader_raygen_debug.rgen COMMON_DEFINE RAY_PIPELINE ENABLE_DEBUG=1
# It also emits my_shader_variants.h with axis constants and filtered X-macros
# for C++ selection code.
shaderTypeSuffixes = {
    ".comp", ".vert", ".geom", ".frag", ".rgen", ".rchit", ".rahit", ".rmiss", ".rint"
}

def getVariantMatrixToken(value):
    token = re.sub("[^a-zA-Z0-9]+", "_", value).strip("_")
    if len(token) == 0:
        token = "none"
    return token.upper()

def getVariantMatrixSuffixNameAndType(inputFile, lineno, suffix):
    if suffix == "-":
        return "", ""

    suffixName, suffixType = os.path.splitext(suffix)
    if suffixType != "" and suffixType not in shaderTypeSuffixes:
        print(f'{inputFile}:{lineno}: invalid shader type "{suffixType}" in variant matrix suffix "{suffix}"')
        return None, None

    return suffixName, suffixType

def writeVariantMatrixHeader(inputFile, matrix, axisOrder, variants):
    if args.binary:
        return

    baseToken = getVariantMatrixToken(matrix["base"])
    destFile = os.path.join(args.output, matrix["base"] + "_variants.h")
    lines = [
        "#pragma once",
        "",
        f"// Generated by compile_shaders.py from {os.path.basename(inputFile)}.",
        "",
    ]

    for axisName in axisOrder:
        axisToken = getVariantMatrixToken(axisName)
        for value in matrix["axes"][axisName]:
            valueToken = getVariantMatrixToken(value["label"])
            lines.append(f"#define RTX_SHADER_VARIANT_MATRIX_{baseToken}_{axisToken}_{valueToken} {value['index']}")
        lines.append("")

    for variant in variants:
        lines.append(f"#include <rtx_shaders/{variant['name']}.h>")
    lines.append("")

    variantTypes = sorted(set([variant["type"] for variant in variants]))

    for axisName in axisOrder:
        axisToken = getVariantMatrixToken(axisName)
        axisIndex = axisOrder.index(axisName)

        for value in matrix["axes"][axisName]:
            valueToken = getVariantMatrixToken(value["label"])
            for variantType in variantTypes:
                variantTypeToken = getVariantMatrixToken(variantType)
                matchingVariants = [
                    variant for variant in variants
                    if variant["axisValues"][axisIndex] == value["index"] and variant["type"] == variantType
                ]

                if len(matchingVariants) == 0:
                    continue

                macroName = f"RTX_SHADER_VARIANT_MATRIX_{baseToken}_{axisToken}_{valueToken}_{variantTypeToken}"
                lines.append(f"#define {macroName}(X) \\")

                for i, variant in enumerate(matchingVariants):
                    axisValues = ", ".join([str(axisValue) for axisValue in variant["axisValues"]])
                    line = f"  X({axisValues}, {variant['name']})"
                    if i != len(matchingVariants) - 1:
                        line += " \\"
                    lines.append(line)

                lines.append("")

    contents = "\n".join(lines)
    if os.path.exists(destFile):
        with open(destFile, "r") as file:
            if file.read() == contents:
                return

    with open(destFile, "w") as file:
        file.write(contents)

def expandVariantMatrix(inputFile, lineno, inputType, matrix):
    axes = matrix["axes"]
    axisOrder = matrix["order"] if matrix["order"] is not None else list(axes.keys())

    if len(axisOrder) == 0:
        print(f'{inputFile}:{lineno}: variant matrix has no axes')
        return []

    if len(axisOrder) != len(set(axisOrder)):
        print(f'{inputFile}:{lineno}: variant matrix order contains a duplicate axis')
        return []

    for axisName in axisOrder:
        if axisName not in axes:
            print(f'{inputFile}:{lineno}: variant matrix order references unknown axis "{axisName}"')
            return []

    for axisName in axes:
        if axisName not in axisOrder:
            print(f'{inputFile}:{lineno}: variant matrix axis "{axisName}" is not present in the order')
            return []

    combinations = [([], None, list(matrix["common"]), [])]

    for axisName in axisOrder:
        nextCombinations = []
        for value in axes[axisName]:
            suffixName, suffixType = getVariantMatrixSuffixNameAndType(inputFile, lineno, value["suffix"])

            if suffixName is None:
                return []

            for nameParts, variantType, variantDefines, axisValues in combinations:
                if suffixType != "" and variantType is not None and suffixType != variantType:
                    print(f'{inputFile}:{lineno}: variant matrix generated conflicting shader types "{variantType}" and "{suffixType}"')
                    return []

                nextNameParts = list(nameParts)
                if suffixName != "":
                    nextNameParts.append(suffixName)

                nextVariantType = suffixType if suffixType != "" else variantType
                nextCombinations.append((nextNameParts, nextVariantType, variantDefines + value["defines"], axisValues + [value["index"]]))

        combinations = nextCombinations

    result = []
    variants = []
    for nameParts, variantType, defines, axisValues in combinations:
        if variantType is None:
            if len(inputType) == 0:
                print(f'{inputFile}:{lineno}: shader type not specified in matrix axis or in the file name')
                return []
            variantType = inputType

        variantName = matrix["base"]
        if len(nameParts) != 0:
            variantName += "_" + "_".join(nameParts)

        variants.append({
            "name": variantName,
            "type": variantType,
            "axisValues": axisValues,
        })
        result.append([variantName + variantType] + defines)

    writeVariantMatrixHeader(inputFile, matrix, axisOrder, variants)

    return result

def parseShaderVariants(inputFile):
    result = []
    lineno = 0
    inputWithType = getShaderName(inputFile)
    inputName, inputType = os.path.splitext(inputWithType)
    endvariantsFound = False
    matrix = None
    with open(inputFile, "r") as file:
        for line in file:
            lineno += 1
            if line.startswith("//!variant-matrix"):
                if len(result) != 0 or matrix is not None:
                    print(f'{inputFile}:{lineno}: variant matrix must be the first variant declaration')
                    return []

                parts = line.split()
                if len(parts) != 2:
                    print(f'{inputFile}:{lineno}: invalid shader variant matrix specification')
                    return []

                matrix = {
                    "base": parts[1],
                    "common": [],
                    "axes": {},
                    "order": None,
                }

            elif line.startswith("//!variant"):
                if matrix is not None:
                    print(f'{inputFile}:{lineno}: explicit variants cannot be mixed with a variant matrix')
                    return []

                parts = line.split()
                if len(parts) < 2:
                    print(f'{inputFile}:{lineno}: invalid shader variant specification')
                    return []

                # Parse the variant name and see if it has a shader type override
                variantName, variantType = os.path.splitext(parts[1])
                if len(variantType) != 0:
                    variantWithType = parts[1]
                else:
                    if len(inputType) == 0:
                        print(f'{inputFile}:{lineno}: shader type not specified here or in the file name')
                        return []
                    variantWithType = variantName + inputType

                # Concatenate the variant name back with the defines
                result.append([variantWithType] + parts[2:])

            elif line.startswith("//!>"):
                parts = line.split()
                if matrix is not None:
                    if len(parts) < 2:
                        continue

                    command = parts[1]
                    if command == "common":
                        matrix["common"] += parts[2:]
                    elif command == "axis":
                        if len(parts) < 4:
                            print(f'{inputFile}:{lineno}: invalid variant matrix axis declaration')
                            return []

                        axisName = parts[2]
                        suffix = parts[3]
                        if axisName not in matrix["axes"]:
                            matrix["axes"][axisName] = []

                        suffixName, _ = getVariantMatrixSuffixNameAndType(inputFile, lineno, suffix)
                        if suffixName is None:
                            return []

                        label = "none" if suffix == "-" else suffixName
                        matrix["axes"][axisName].append({
                            "suffix": suffix,
                            "defines": parts[4:],
                            "label": label,
                            "index": len(matrix["axes"][axisName]),
                        })
                    elif command == "order":
                        matrix["order"] = parts[2:]
                    else:
                        print(f'{inputFile}:{lineno}: unknown variant matrix command "{command}"')
                        return []

                    continue

                if len(result) == 0:
                    print(f'{inputFile}:{lineno}: variant continuation must follow a declaration')
                    return []

                if len(parts) > 1:
                    # Append the declarations found on this line to the previous variant
                    result[-1] += parts[1:]

            elif line.startswith("//!end-variants"):
                endvariantsFound = True
                if matrix is not None:
                    result = expandVariantMatrix(inputFile, lineno, inputType, matrix)
                break

            elif (line.startswith("//!") or line.startswith("//>")) and len(result) != 0:
                print(f'{inputFile}:{lineno}: warning: this looks like a variant declaration but is not one')

    if matrix is not None:
        if not endvariantsFound:
            print(f'{inputFile}:{lineno}: no !end-variants found in the file')
        return result
    elif len(result) == 0:
        result = [[inputWithType]]
    elif not endvariantsFound:
        # If there are any !variant declarations, there must be an !endvariants statement somewhere
        print(f'{inputFile}:{lineno}: no !end-variants found in the file')
        return []
    return result

tasks = []

for root, dirs, files in os.walk(args.input):
    for name in files:
        task = None
        inputFile = os.path.join(root, name)
        if name.endswith(".comp") \
        or name.endswith(".vert") \
        or name.endswith(".geom") \
        or name.endswith(".frag") \
        or name.endswith(".rgen") \
        or name.endswith(".rchit") \
        or name.endswith(".rahit") \
        or name.endswith(".rmiss") \
        or name.endswith(".rint"):
            task = createGlslangTask(inputFile)
            if task.needsBuild():
                tasks.append(task)

        elif name.endswith(".slang"):
            variants = parseShaderVariants(inputFile)

            if len(variants) == 0:
                # Couldn't parse the variant specifications, exit with an error code
                sys.exit(2)

            # Create tasks for each variant
            for variantSpec in variants:
                task = createSlangTask(inputFile, variantSpec)
                if task.needsBuild():
                    tasks.append(task)

if len(tasks):
    threads = []
    threadCount = multiprocessing.cpu_count() if args.parallel else 1
    for i in range(threadCount):
        thread = threading.Thread(target = runTasks, args = (tasks,))
        thread.start()
        threads.append(thread)
        
    for thread in threads:
        thread.join()

if terminate:
    sys.exit(1)

def packShaders(packagePath, listFile, spvFiles, packager):
    def packShadersStep():
        os.makedirs(os.path.dirname(packagePath), exist_ok = True)
        with open(listFile, 'w') as file:
            file.write('\n'.join(spvFiles) + '\n')

        command = [packager, '-l', listFile, '-o', packagePath, '-b', os.path.abspath(args.output), '-c', '0']
        process = subprocess.run(command, stdout = subprocess.PIPE, stderr = subprocess.PIPE)
        output = (process.stdout + process.stderr).decode('utf-8', errors = 'replace').strip()
        if process.returncode == 0:
            os.remove(listFile)
        return (process.returncode, output)
    return packShadersStep

# The header is left untouched when its contents would not change, so that a rebuild which produces an identical package
# does not force the sources including it to recompile.
def writePackageHeader(name, size, crc32):
    content = '#pragma once\n\n#include <cstdint>\n\n' \
        f'static constexpr const char* kShaderPackageName = "{name}";\n' \
        f'static constexpr uint32_t kShaderPackageSize = {size};\n' \
        f'static constexpr uint32_t kShaderPackageCrc32 = {crc32};\n'
    if os.path.exists(packageHeaderPath):
        with open(packageHeaderPath, 'r') as file:
            if file.read() == content:
                return
    os.makedirs(os.path.dirname(packageHeaderPath), exist_ok = True)
    with open(packageHeaderPath, 'w') as file:
        file.write(content)

def compressShaderPackage(packagePath, compressedPath):
    def compressShadersStep():
        process = subprocess.run([args.blobcompress, packagePath, compressedPath], stdout = subprocess.PIPE, stderr = subprocess.PIPE)
        output = (process.stdout + process.stderr).decode('utf-8', errors = 'replace').strip()
        return (process.returncode, output)
    return compressShadersStep

# Writes the header with the uncompressed package size and the CRC32 of the final package file.
def writePackageHeaderStep(packagePath, uncompressedPath):
    def writeHeaderStep():
        crc32 = 0
        with open(packagePath, 'rb') as file:
            while True:
                chunk = file.read(1 << 20)
                if not chunk:
                    break
                crc32 = zlib.crc32(chunk, crc32)
        size = os.path.getsize(uncompressedPath)
        writePackageHeader(os.path.basename(packagePath), size, f'0x{crc32 & 0xffffffff:08x}')
        return (0, '')
    return writeHeaderStep

# Creates the tasks that turn the compiled .spv shaders into the final package.
# The returned list is ordered by dependency: .spv files -> uncompressed package -> optional compressed package -> header.
def createPackageTasks(packagePath):
    scriptDir = os.path.dirname(os.path.realpath(__file__))
    packager = os.path.normpath(os.path.join(scriptDir, '..', 'external', 'rtxio', 'bin', 'x64', 'RtxIoResourcePackager.exe'))
    if not os.path.exists(packager):
        print(f'RTX IO packager not found: {packager}')
        return None

    outputDir = os.path.abspath(args.output)
    spvFiles = sorted(os.path.join(outputDir, x) for x in os.listdir(outputDir) if x.endswith('.spv'))
    if len(spvFiles) == 0:
        print(f'No .spv shaders found in {outputDir} to package.')
        return None

    finalPath = os.path.abspath(packagePath)

    # Compression is optional and is skipped when shader_blob_compress is not available.
    compress = bool(args.blobcompress) and os.path.exists(args.blobcompress)
    if args.blobcompress and not compress:
        print(f'shader_blob_compress not found: {args.blobcompress}, skipping package compression.')

    # Without compression the packager writes straight to the final path,
    # which is equivalent to renaming the intermediate package to packagePath.
    pkgPath = finalPath + '.pkg' if compress else finalPath

    # The artifacts are not interchangeable between compression modes, so switching discards them.
    modePath = finalPath + '.mode'
    mode = 'compressed' if compress else 'uncompressed'
    previousMode = None
    if os.path.exists(modePath):
        with open(modePath, 'r') as file:
            previousMode = file.read().strip()
    if previousMode != mode:
        for stale in [finalPath, finalPath + '.pkg', packageHeaderPath]:
            if os.path.exists(stale):
                os.remove(stale)
        os.makedirs(os.path.dirname(finalPath), exist_ok = True)
        with open(modePath, 'w') as file:
            file.write(mode + '\n')

    packTask = Task()
    packTask.customName = f'{os.path.basename(pkgPath)} ({len(spvFiles)} shaders)'
    packTask.inputs = spvFiles + [packager]
    packTask.outputs = [pkgPath]
    packTask.commands = [packShaders(pkgPath, pkgPath + '.list.txt', spvFiles, packager)]
    tasks = [packTask]

    if compress:
        compressTask = Task()
        compressTask.customName = os.path.basename(finalPath)
        compressTask.inputs = [pkgPath, args.blobcompress]
        compressTask.outputs = [finalPath]
        compressTask.commands = [compressShaderPackage(pkgPath, finalPath)]
        tasks.append(compressTask)

    headerTask = Task()
    headerTask.customName = os.path.basename(packageHeaderPath)
    headerTask.inputs = [finalPath, pkgPath]
    headerTask.outputs = [packageHeaderPath]
    headerTask.commands = [writePackageHeaderStep(finalPath, pkgPath)]
    tasks.append(headerTask)

    return tasks

if args.package:
    packageTasks = createPackageTasks(args.package)
    if packageTasks is None:
        sys.exit(1)

    runTasks(packageTasks)

    if terminate:
        sys.exit(1)

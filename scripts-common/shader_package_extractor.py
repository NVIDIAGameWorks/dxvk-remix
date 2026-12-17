"""Extracts the shader package embedded into a Remix DLL, and optionally strips it from the DLL.

The package is embedded as an RCDATA resource named after the uppercased package file name,
as declared in src/dxvk/rtx_shaders.rc.in. The extracted file is identical to the package
file of a build with embed_shader_package disabled. The runtime loads such a file from
the DLL directory when the DLL has no embedded package.

Stripping the package rewrites the DLL, which invalidates its Authenticode signature.
"""

import argparse
import ctypes
import os
import sys
import zlib
from ctypes import wintypes

kDefaultResourceName = 'RTX_SHADERS.DAT'
kRtRcData = 10
kLoadLibraryAsDatafile = 0x00000002
kLoadLibraryAsImageResource = 0x00000020

kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)

kernel32.LoadLibraryExW.argtypes = [wintypes.LPCWSTR, wintypes.HANDLE, wintypes.DWORD]
kernel32.LoadLibraryExW.restype = wintypes.HMODULE
kernel32.FreeLibrary.argtypes = [wintypes.HMODULE]
kernel32.FreeLibrary.restype = wintypes.BOOL
kernel32.FindResourceExW.argtypes = [wintypes.HMODULE, ctypes.c_void_p, wintypes.LPCWSTR, wintypes.WORD]
kernel32.FindResourceExW.restype = wintypes.HANDLE
kernel32.LoadResource.argtypes = [wintypes.HMODULE, wintypes.HANDLE]
kernel32.LoadResource.restype = wintypes.HANDLE
kernel32.LockResource.argtypes = [wintypes.HANDLE]
kernel32.LockResource.restype = ctypes.c_void_p
kernel32.SizeofResource.argtypes = [wintypes.HMODULE, wintypes.HANDLE]
kernel32.SizeofResource.restype = wintypes.DWORD

EnumResLangProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HMODULE, ctypes.c_void_p, ctypes.c_void_p,
                                     wintypes.WORD, ctypes.c_ssize_t)
kernel32.EnumResourceLanguagesW.argtypes = [wintypes.HMODULE, ctypes.c_void_p, wintypes.LPCWSTR,
                                            EnumResLangProc, ctypes.c_ssize_t]
kernel32.EnumResourceLanguagesW.restype = wintypes.BOOL

kernel32.BeginUpdateResourceW.argtypes = [wintypes.LPCWSTR, wintypes.BOOL]
kernel32.BeginUpdateResourceW.restype = wintypes.HANDLE
kernel32.UpdateResourceW.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.LPCWSTR, wintypes.WORD,
                                     ctypes.c_void_p, wintypes.DWORD]
kernel32.UpdateResourceW.restype = wintypes.BOOL
kernel32.EndUpdateResourceW.argtypes = [wintypes.HANDLE, wintypes.BOOL]
kernel32.EndUpdateResourceW.restype = wintypes.BOOL


def fail(message):
    print(f'Error: {message}', file=sys.stderr)
    sys.exit(1)


def winError(message):
    return f'{message}: {ctypes.WinError(ctypes.get_last_error())}'


# Returns the language IDs under which the resource is stored, and the data stored under the first one.
# Returns no languages and no data when the DLL has no such resource.
def readResource(dllPath, name):
    hModule = kernel32.LoadLibraryExW(dllPath, None, kLoadLibraryAsDatafile | kLoadLibraryAsImageResource)
    if not hModule:
        fail(winError(f'unable to load {dllPath}'))

    try:
        languages = []

        @EnumResLangProc
        def collectLanguage(hModule, lpType, lpName, language, lParam):
            languages.append(language)
            return True

        # The enumeration fails when the resource does not exist, which leaves the list empty.
        kernel32.EnumResourceLanguagesW(hModule, kRtRcData, name, collectLanguage, 0)
        if not languages:
            return [], None

        hResource = kernel32.FindResourceExW(hModule, kRtRcData, name, languages[0])
        hGlobal = kernel32.LoadResource(hModule, hResource) if hResource else None
        pData = kernel32.LockResource(hGlobal) if hGlobal else None
        size = kernel32.SizeofResource(hModule, hResource) if hResource else 0
        if not pData or size == 0:
            fail(winError(f'unable to read resource {name} from {dllPath}'))

        # The data has to be copied before the module is freed.
        return languages, ctypes.string_at(pData, size)
    finally:
        kernel32.FreeLibrary(hModule)


def stripResource(dllPath, name, languages):
    hUpdate = kernel32.BeginUpdateResourceW(dllPath, False)
    if not hUpdate:
        fail(winError(f'unable to open {dllPath} for update'))

    for language in languages:
        # Null data deletes the resource.
        if not kernel32.UpdateResourceW(hUpdate, kRtRcData, name, language, None, 0):
            error = winError(f'unable to remove resource {name} from {dllPath}')
            kernel32.EndUpdateResourceW(hUpdate, True)
            fail(error)

    if not kernel32.EndUpdateResourceW(hUpdate, False):
        fail(winError(f'unable to write {dllPath}'))


def main():
    parser = argparse.ArgumentParser(description='Extracts the shader package embedded into a Remix DLL, '
                                                 'and optionally strips it from the DLL.')
    parser.add_argument('dll', help='Path to the DLL with the embedded shader package, such as d3d9.dll.')
    parser.add_argument('-o', '--output', default=None,
                        help='Path of the extracted package. '
                             'Defaults to the lowercased resource name in the DLL directory, '
                             'where the runtime looks for the package file.')
    parser.add_argument('-s', '--strip', action='store_true',
                        help='Strip the package from the DLL after extracting it. The DLL is modified in place.')
    parser.add_argument('--no-extract', action='store_true',
                        help='Do not write the package. Use with --strip to only strip it from the DLL.')
    parser.add_argument('-n', '--name', default=kDefaultResourceName,
                        help=f'Resource name of the package. Defaults to {kDefaultResourceName}.')
    args = parser.parse_args()

    if os.name != 'nt':
        fail('this script uses Win32 resource APIs and only runs on Windows.')

    dllPath = os.path.abspath(args.dll)
    if not os.path.isfile(dllPath):
        fail(f'{dllPath} was not found.')

    if args.no_extract and not args.strip:
        fail('--no-extract does nothing without --strip.')

    name = args.name.upper()
    languages, data = readResource(dllPath, name)
    if not languages:
        fail(f'{dllPath} has no embedded shader package named {name}.')

    if len(languages) > 1:
        print(f'Warning: resource {name} exists in {len(languages)} languages. '
              f'The one with language ID 0x{languages[0]:04x} is extracted.')

    print(f'Found shader package {name} in {dllPath}: {len(data)} bytes, CRC32 0x{zlib.crc32(data) & 0xffffffff:08x}.')

    if not args.no_extract:
        outputPath = os.path.abspath(args.output if args.output else
                                     os.path.join(os.path.dirname(dllPath), name.lower()))
        outputDir = os.path.dirname(outputPath)
        if outputDir:
            os.makedirs(outputDir, exist_ok=True)

        try:
            with open(outputPath, 'xb') as output:
                output.write(data)
        except FileExistsError:
            with open(outputPath, 'rb') as existing:
                if os.path.samefile(outputPath, dllPath) or existing.read(len(data) + 1) != data:
                    fail(f'Cannot extract to {outputPath}; choose a different output file.')

        print(f'Extracted the shader package to {outputPath}.')

    if args.strip:
        dllSize = os.path.getsize(dllPath)
        stripResource(dllPath, name, languages)
        print(f'Stripped the shader package from {dllPath}: {dllSize} -> {os.path.getsize(dllPath)} bytes.')


if __name__ == '__main__':
    main()

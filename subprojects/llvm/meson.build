# Static 32-bit LLVM for the Windows i915 OpenGL driver. The files stay outside
# the source tree; pass their location with -Dllvm:llvm-dir=<folder>.
project('llvm', ['cpp'], meson_version : '>= 1.1')

fs = import('fs')
prefix = get_option('llvm-dir')
if prefix == ''
  error('Set -Dllvm:llvm-dir to a folder with a static LLVM build')
endif

config = fs.read(prefix / 'include/llvm/Config/llvm-config.h')
version = config.split('#define LLVM_VERSION_STRING "')[1].split('"')[0]

libs = run_command(
  find_program('python3'), '-c', '''
import pathlib, re, sys
other = ("AArch64|AMDGPU|ARC|ARM|AVR|BPF|CSKY|DirectX|Hexagon|Lanai|LoongArch|M68k|Mips|MSP430|NVPTX|"
         "PowerPC|RISCV|Sparc|SPIRV|SystemZ|VE|WebAssembly|XCore|Xtensa")
skip = re.compile("libLLVM(" + other + ")(AsmParser|CodeGen|Desc|Disassembler|Info|Utils|TargetMCA|Analysis)")
for f in sorted(pathlib.Path(sys.argv[1]).glob("libLLVM*.a")):
    if not skip.match(f.name) and not f.name.endswith(".dll.a"):
        print(f.as_posix())
''', prefix / 'lib', check : true).stdout().strip().split('\n')

# The archives refer to each other in circles.
dep_llvm = declare_dependency(
  include_directories : include_directories(prefix / 'include', is_system : true),
  compile_args : ['-D__STDC_CONSTANT_MACROS', '-D__STDC_FORMAT_MACROS', '-D__STDC_LIMIT_MACROS',
                  '-DLLVM_BUILD_STATIC'],
  link_args : ['-Wl,--start-group'] + libs + ['-Wl,--end-group',
               '-lzstd', '-lz', '-lpsapi', '-lshell32', '-lole32', '-luuid', '-ladvapi32', '-lws2_32', '-lntdll'],
  version : version,
)
has_rtti = true
irbuilder_h = files(prefix / 'include/llvm/IR/IRBuilder.h')

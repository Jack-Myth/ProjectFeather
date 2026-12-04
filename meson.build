project(
  'project-feather',
  'cpp',
  meson_version : '>=1.11.0',
  version : '0.3.1',
  default_options : [
    'cpp_std=c++20',
    'warning_level=2',
  ],
)

if get_option('type_contracts').enable_auto_if(get_option('buildtype') == 'debug').enabled()
  add_project_arguments('-DFEATHER_TYPE_CONTRACTS=1', language : 'cpp')
endif

IsWindows = host_machine.system() == 'windows'
NativeLoaderSystemDependency = meson.get_compiler('cpp').find_library('dl', required : false)
FfiEnabled = get_option('ffi').require(
  host_machine.system() in ['windows', 'linux'] and host_machine.cpu_family() == 'x86_64',
  error_message : 'FFI requires Windows or Linux x64').allowed()
FfiDependencies = []
if FfiEnabled
  add_languages('c', native : false)
  FfiDependencies += dependency('libffi', static : IsWindows,
    default_options : ['default_library=static', 'tests=false'], allow_fallback : true)
  add_project_arguments('-DFEATHER_ENABLE_FFI=1', language : 'cpp')
endif

if not get_option('render2d').disabled() or get_option('audio')
  add_languages('c', native : false)
endif

if host_machine.system() == 'windows'
  add_project_arguments('/wd4251', language : 'cpp')
endif

FeatherSources = files(
  'src/Value/Value.cpp',
  'src/Value/BinaryArchive.cpp',
  'src/Value/ByteBuffer.cpp',
  'src/Value/StringMembers.cpp',
  'src/Bytecode/Bytecode.cpp',
  'src/Bytecode/ProgramImage.cpp',
  'src/Bytecode/SymbolImage.cpp',
  'src/Vm/Vm.cpp',
  'src/Vm/Gc.cpp',
  'src/Embed/NativeModuleBuilder.cpp',
  'src/Embed/NativeClass.cpp',
  'src/Protocol/Json.cpp',
  'src/Vm/Idle.cpp',
  'src/Vm/MessageArchive.cpp',
  'src/Object/Object.cpp',
  'src/Compiler/Compiler.cpp',
  'src/Embed/Import.cpp',
)

AotEnabled = get_option('aot').enabled()
if AotEnabled
  assert(host_machine.system() in ['windows', 'linux'] and host_machine.cpu_family() == 'x86_64',
    'AOT object emission and linking currently support Windows and Linux x64')
  add_project_arguments('-DFEATHER_ENABLE_AOT=1', language : 'cpp')
  FeatherSources += files('src/Aot/FncLoader.cpp')
endif
JitEnabled = get_option('jit').require(host_machine.cpu_family() == 'x86_64',
  error_message : 'The AsmJit backend requires x86-64').allowed()
CodegenEnabled = JitEnabled or get_option('aot').enabled()
if CodegenEnabled
  add_project_arguments('-DFEATHER_ENABLE_CODEGEN=1', language : 'cpp')
  FeatherSources += files('src/Codegen/Analysis.cpp', 'src/Codegen/RuntimeAbi.cpp')
endif
JitLibraries = []
JitIncludes = []
JitArguments = []
# CMake otherwise selects /MDd for Debug even when Meson uses the LLVM SDK's /MD.
PlatformCMakeDefines = {'CMAKE_POSITION_INDEPENDENT_CODE': true}
if meson.get_compiler('cpp').get_id() == 'msvc'
  CrtNames = {'md': 'MultiThreadedDLL', 'mdd': 'MultiThreadedDebugDLL',
              'mt': 'MultiThreaded', 'mtd': 'MultiThreadedDebug'}
  Crt = get_option('b_vscrt')
  if CrtNames.has_key(Crt)
    PlatformCMakeDefines = {'CMAKE_POLICY_DEFAULT_CMP0091': 'NEW', 'CMAKE_MSVC_RUNTIME_LIBRARY': CrtNames[Crt]}
  endif
endif
if JitEnabled
  CMake = import('cmake')
  AsmOptions = CMake.subproject_options()
  AsmOptions.add_cmake_defines(PlatformCMakeDefines + {'ASMJIT_STATIC': true, 'ASMJIT_NO_AARCH64': true,
    'ASMJIT_NO_COMPILER': true, 'ASMJIT_NO_BUILDER': true, 'ASMJIT_NO_NATVIS': true,
    'ASMJIT_NO_INSTALL': true, 'ASMJIT_NO_CUSTOM_FLAGS': true, 'CMAKE_POLICY_DEFAULT_CMP0156': 'NEW'})
  AsmProject = CMake.subproject('asmjit', options : AsmOptions)
  JitLibraries += AsmProject.target('asmjit')
  JitIncludes += AsmProject.include_directories('asmjit')
  JitArguments += ['-DASMJIT_STATIC', '-DASMJIT_NO_AARCH64', '-DASMJIT_NO_COMPILER',
    '-DASMJIT_NO_BUILDER', '-DASMJIT_NO_UJIT']
  add_project_arguments('-DFEATHER_ENABLE_JIT=1', language : 'cpp')
  FeatherSources += files('src/Jit/JitEngine.cpp', 'src/Jit/X64/AsmJitBackend.cpp')
endif

if FfiEnabled
  FeatherSources += files('modules/ffi/Ffi.cpp', 'modules/ffi/Utilities.cpp')
endif

if get_option('debugger')
  FeatherSources += files(
    'src/Debug/Debug.cpp',
    'src/Debug/Dap.cpp',
  )
endif

# Core and the optional debugger are one position-independent static runtime.
# Interpreter binaries link it whole so the debugger is really bundled;
# the compiler and native modules pull only referenced objects. No target
# requires a sibling feather-core.dll.
FeatherRuntime = static_library(
  'feather-runtime',
  FeatherSources,
  link_whole : JitLibraries,
  cpp_args : JitArguments,
  include_directories : [include_directories('include')] + JitIncludes,
  dependencies : FfiDependencies,
  pic : true,
  install : true,
)

FeatherDependency = declare_dependency(
  link_with : FeatherRuntime,
  dependencies : FfiDependencies + [NativeLoaderSystemDependency],
  include_directories : include_directories('include'),
)
FeatherBundledDependency = declare_dependency(
  link_whole : FeatherRuntime,
  dependencies : FfiDependencies,
  include_directories : include_directories('include'),
)
install_subdir('include/Feather', install_dir : get_option('includedir'))

ThreadDependency = dependency('threads')
SocketSystemDependencies = []
if get_option('debugger') and host_machine.system() == 'windows'
  SocketSystemDependencies += meson.get_compiler('cpp').find_library('ws2_32', required : true)
endif

FeatherCliSources = files('src/Cli/Main.cpp', 'src/Cli/File.cpp', 'src/Cli/Runner.cpp',
  'src/Cli/ModuleLoader.cpp', 'src/Cli/NativeModules.cpp')
FeatherVmCliSources = files('src/Cli/VmMain.cpp', 'src/Cli/File.cpp', 'src/Cli/Runner.cpp',
  'src/Cli/ModuleLoader.cpp', 'src/Cli/NativeModules.cpp')
FeatherCliArguments = ['-DFEATHER_CLI_SOURCE_LOADER=1']
if get_option('debugger')
  FeatherCliSources += files('src/Cli/Socket.cpp', 'src/Cli/DebugHost.cpp')
  FeatherCliArguments += '-DFEATHER_CLI_DEBUGGER=1'
endif

PgoLinkArgs = []
if get_option('msvc_pgo') != 'off'
  assert(meson.get_compiler('cpp').get_id() == 'msvc' and get_option('b_lto'),
    'MSVC PGO requires cl.exe and b_lto=true')
  # LINK derives a separate PGD from each executable's output filename.
  PgoLinkArgs = get_option('msvc_pgo') == 'generate' ? ['/GENPROFILE'] : ['/USEPROFILE']
endif

FeatherCli = executable('feather', FeatherCliSources, link_args : PgoLinkArgs,
  cpp_args : FeatherCliArguments,
  dependencies : [FeatherBundledDependency, NativeLoaderSystemDependency] + SocketSystemDependencies,
  install : true)
CompilerLinkDepends = []
if AotEnabled
  LlvmPrefix = get_option('llvm_prefix')
  LlvmConfigName = IsWindows ? 'bin/llvm-config.exe' : 'bin/llvm-config'
  LlvmConfig = find_program(LlvmPrefix == '' ? ['llvm-config', 'llvm-config-21', 'llvm-config-22'] : LlvmPrefix / LlvmConfigName)
  LlvmVersion = run_command(LlvmConfig, '--version', check : true).stdout().strip()
  assert(LlvmVersion.version_compare('>=21') and LlvmVersion.version_compare('<23'), 'AOT requires LLVM 21 or 22')
  LlvmInclude = run_command(LlvmConfig, '--includedir', check : true).stdout().strip()
  LlvmLibDir = run_command(LlvmConfig, '--libdir', check : true).stdout().strip()
  LlvmArgs = []
  if not IsWindows and run_command(LlvmConfig, '--shared-mode', check : true).stdout().strip() == 'shared'
    LlvmArgs = run_command(LlvmConfig, '--ldflags', '--libs', '--link-shared', 'x86', 'passes', check : true).stdout().strip().split()
    LlvmArgs += ['-Wl,-rpath,' + LlvmLibDir]
  else
    foreach Lib : run_command(LlvmConfig, '--libnames', '--link-static', 'x86', 'passes', check : true).stdout().strip().split()
      LlvmArgs += LlvmLibDir / Lib
    endforeach
    LlvmArgs += run_command(LlvmConfig, '--system-libs', '--link-static', 'x86', 'passes', check : true).stdout().strip().split()
  endif
  LlvmCompileArgs = meson.get_compiler('cpp').get_id() == 'msvc' ? ['/external:I' + LlvmInclude, '/external:W0'] : ['-isystem', LlvmInclude]
  LlvmDependency = declare_dependency(compile_args : LlvmCompileArgs, link_args : LlvmArgs)
  SdkDeps = []
  if IsWindows
    foreach Dep : FfiDependencies
      SdkDeps += Dep.as_link_whole()
    endforeach
  endif
  AotSdk = static_library('feather-standalone', 'src/Aot/Standalone.cpp', 'src/Cli/Runner.cpp',
    'src/Cli/File.cpp', 'src/Cli/ModuleLoader.cpp', 'src/Cli/NativeModules.cpp', 'modules/stdio/StdIo.cpp',
    cpp_args : '-DFEATHER_STANDALONE_HOST=1', include_directories : include_directories('include'),
    link_whole : FeatherRuntime, dependencies : SdkDeps, pic : true, install : true, install_dir : get_option('bindir'))
  CompilerLinkDepends += AotSdk
  Config = configuration_data()
  Config.set10('FEATHER_MSVC_LTCG', get_option('b_lto') and meson.get_compiler('cpp').get_id() == 'msvc')
  LldName = IsWindows ? 'lld-link.exe' : 'ld.lld'
  Config.set_quoted('FEATHER_LLD_PATH', run_command(LlvmConfig, '--bindir', check : true).stdout().strip().replace('\\', '/') / LldName)
  Config.set_quoted('FEATHER_SDK_NAME', import('fs').name(AotSdk.full_path()))
  configure_file(input : 'src/Aot/AotConfig.hpp.in', output : 'AotConfig.hpp', configuration : Config)
  AotBackend = shared_module('feather-aot', 'src/Aot/Compiler.cpp', 'src/Aot/LlvmEmitter.cpp',
    'src/Aot/Linker.cpp', 'src/Cli/File.cpp', 'src/Cli/NativeModules.cpp',
    name_prefix : '', cpp_args : '-DFEATHER_CLI_SOURCE_LOADER=1',
    dependencies : [FeatherDependency, NativeLoaderSystemDependency, LlvmDependency],
    install : true, install_dir : get_option('bindir'))
  CompilerLinkDepends += AotBackend
endif
FeatherCompilerCli = executable('featherc', 'src/Cli/CompilerMain.cpp',
  'src/Cli/File.cpp', 'src/Cli/NativeModules.cpp', cpp_args : '-DFEATHER_CLI_SOURCE_LOADER=1',
  link_args : PgoLinkArgs,
  link_depends : CompilerLinkDepends,
  dependencies : [FeatherDependency, NativeLoaderSystemDependency], install : true)
FeatherVmCli = executable('feathervm', FeatherVmCliSources,
  link_args : PgoLinkArgs,
  dependencies : [FeatherDependency, NativeLoaderSystemDependency],
  install : true)

if get_option('debugger')
  FeatherDebuggerCli = executable('feather-debugger',
    'src/Cli/DebuggerMain.cpp', 'src/Cli/Socket.cpp',
    dependencies : [FeatherDependency] + SocketSystemDependencies,
    install : true)
endif

subdir('modules')
if get_option('build_tests')
  subdir('tests')
endif
subdir('benchmarks')

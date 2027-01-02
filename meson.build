project(
  'project-feather',
  'cpp',
  meson_version : '>=1.11.0',
  version : '0.4.0',
  default_options : [
    'cpp_std=c++20',
    'default_library=shared',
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
    default_options : ['default_library=static', 'tests=false', 'b_lto=false'], allow_fallback : true)
endif

BuildModules = get_option('build_modules')
if BuildModules
  add_languages('c', native : false)
endif

if host_machine.system() == 'windows'
  add_project_arguments('/wd4251', language : 'cpp')
endif

FeatherRuntimeCoreSources = files(
  'src/Value/Value.cpp',
  'src/Value/BinaryArchive.cpp',
  'src/Value/ByteBuffer.cpp',
  'src/Value/StringMembers.cpp',
  'src/Bytecode/Bytecode.cpp',
  'src/Bytecode/ClassLayout.cpp',
  'src/Vm/TypeDescriptor.cpp',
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
  'src/Embed/Import.cpp',
  'src/Codegen/CodegenHooks.cpp',
)
FeatherSources = FeatherRuntimeCoreSources

CompilerEnabled = get_option('compiler')
CustomSyntaxEnabled = CompilerEnabled and get_option('custom_syntax')
InterpreterEnabled = get_option('interpreter')
DebuggerEnabled = get_option('debugger')
AotEnabled = get_option('aot').enabled()
BuildVmAot = get_option('build_vm_aot')
if BuildVmAot
  assert(AotEnabled, 'Enabling build_vm_aot requires -Daot=enabled')
endif
JitEnabled = get_option('jit').require(host_machine.cpu_family() == 'x86_64',
  error_message : 'The AsmJit backend requires x86-64').allowed()
ExternalJitEnabled = get_option('external_jit') and not JitEnabled
if ExternalJitEnabled
  add_project_arguments('-DFEATHER_EXTERNAL_JIT=1', language : 'cpp')
endif

if not InterpreterEnabled
  assert(AotEnabled, 'Disabling the interpreter requires -Daot=enabled')
  assert(not CompilerEnabled, 'Disabling the interpreter requires -Dcompiler=false')
  assert(not JitEnabled, 'Disabling the interpreter requires -Djit=disabled')
  assert(not DebuggerEnabled, 'Disabling the interpreter requires -Ddebugger=false')
endif

CodegenSources = []
if InterpreterEnabled
  CodegenSources += files(
    'src/Bytecode/Verifier.cpp',
    'src/Codegen/Ir.cpp',
    'src/Codegen/BuildIr.cpp',
    'src/Codegen/Optimize.cpp',
    'src/Codegen/ScalarReplacement.cpp',
    'src/Codegen/CodegenInit.cpp',
  )
endif

CompilerSources = []
if CompilerEnabled
  CompilerSources += files('src/Compiler/Compiler.cpp')
  if CustomSyntaxEnabled
    CompilerSources += files('src/Compiler/SyntaxConfig.cpp', 'src/Compiler/CustomSyntax.cpp')
  endif
endif

if AotEnabled
  assert(host_machine.system() in ['windows', 'linux'] and host_machine.cpu_family() == 'x86_64',
    'AOT object emission and linking currently support Windows and Linux x64')
  FeatherSources += files('src/Aot/FncLoader.cpp')
endif
CodegenEnabled = JitEnabled or ExternalJitEnabled or AotEnabled
if CodegenEnabled
  add_project_arguments('-DFEATHER_ENABLE_CODEGEN=1', language : 'cpp')
  FeatherSources += files('src/Codegen/RuntimeAbi.cpp')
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
  CodegenSources += files('src/Jit/JitEngine.cpp', 'src/Jit/X64/LinearScan.cpp', 'src/Jit/X64/AsmJitBackend.cpp')
endif

FeatherFfiRuntimeSources = []
if FfiEnabled
  FeatherFfiRuntimeSources = files('modules/ffi/Ffi.cpp', 'modules/ffi/BufferPointer.cpp')
  FeatherSources += FeatherFfiRuntimeSources
  if JitEnabled
    CodegenSources += files('src/Jit/X64/Callback.cpp')
  endif
endif

LicenseTexts = []
Fs = import('fs')
if FfiEnabled
  LicenseTexts += Fs.read('modules/ffi/THIRD-PARTY.txt')
endif
if BuildModules
  LicenseTexts += Fs.read('modules/audio/THIRD-PARTY.txt')
  LicenseTexts += Fs.read('modules/render/THIRD-PARTY.txt')
  LicenseTexts += 'jxldec' + '\n' + Fs.read('modules/render/jxldec/LICENSE.md')
endif
configure_file(input : 'scripts/license.txt.in', output : 'license.txt',
  configuration : {'LICENSE_TEXT': '\n\n'.join(LicenseTexts)},
  install : true, install_dir : get_option('datadir') / 'licenses' / 'feather')

DebugSources = []
if DebuggerEnabled
  DebugSources += files(
    'src/Debug/Debug.cpp',
    'src/Debug/Dap.cpp',
  )
endif

subdir('include/Feather')
ThreadDependency = host_machine.system() == 'emscripten' ? [] : dependency('threads')
RuntimeSystemDependencies = [NativeLoaderSystemDependency, ThreadDependency]
RuntimeDependencies = []
foreach Dep : FfiDependencies
  if IsWindows and Dep.type_name() == 'internal'
    RuntimeDependencies += Dep.as_link_whole()
  else
    RuntimeSystemDependencies += Dep
  endif
endforeach
PgoLinkArgs = []
if get_option('msvc_pgo') != 'off'
  assert(meson.get_compiler('cpp').get_id() == 'msvc' and get_option('b_lto'),
    'MSVC PGO requires cl.exe and b_lto=true')
  # LINK derives a separate PGD from each executable or DLL's output filename.
  PgoLinkArgs = get_option('msvc_pgo') == 'generate' ? ['/GENPROFILE'] : ['/USEPROFILE']
endif

LibraryKind = get_option('default_library')
StaticConsumer = LibraryKind == 'static' or (LibraryKind == 'both' and get_option('default_both_libraries') == 'static')
SharedPgoLinkArgs = StaticConsumer ? [] : PgoLinkArgs

FeatherLibrary = library('libfeather', FeatherSources,
  name_prefix : '',
  link_args : SharedPgoLinkArgs,
  cpp_static_args : ['-DFEATHER_STATIC'],
  cpp_shared_args : ['-DFEATHER_BUILD'],
  include_directories : include_directories('include'),
  dependencies : RuntimeDependencies + RuntimeSystemDependencies,
  install : true)
FeatherDependency = declare_dependency(link_with : FeatherLibrary,
  compile_args : StaticConsumer ? ['-DFEATHER_STATIC'] : [],
  include_directories : include_directories('include'))
meson.override_dependency('feather', FeatherDependency)

SharedLibraryPrefix = IsWindows ? '' : 'lib'
if InterpreterEnabled
  FeatherCodegenLibrary = library('feather_codegen', CodegenSources,
    name_prefix : SharedLibraryPrefix,
    link_whole : JitLibraries,
    link_args : SharedPgoLinkArgs,
    cpp_args : JitArguments,
    cpp_static_args : ['-DFEATHER_STATIC'],
    cpp_shared_args : ['-DFEATHER_CODEGEN_BUILD'],
    include_directories : [include_directories('include')] + JitIncludes,
    dependencies : [FeatherDependency],
    install : true)
  FeatherCodegenDependency = declare_dependency(link_with : FeatherCodegenLibrary,
    compile_args : StaticConsumer ? ['-DFEATHER_STATIC'] : [],
    dependencies : [FeatherDependency])
endif
if CompilerEnabled
  FeatherCompilerLibrary = library('feather_compiler', CompilerSources,
    name_prefix : SharedLibraryPrefix,
    link_args : SharedPgoLinkArgs,
    cpp_static_args : ['-DFEATHER_STATIC'],
    cpp_shared_args : ['-DFEATHER_COMPILER_BUILD'],
    include_directories : include_directories('include'),
    dependencies : [FeatherCodegenDependency],
    install : true)
  FeatherCompilerDependency = declare_dependency(link_with : FeatherCompilerLibrary,
    compile_args : StaticConsumer ? ['-DFEATHER_STATIC'] : [],
    dependencies : [FeatherCodegenDependency])
endif
if DebuggerEnabled
  FeatherDebugLibrary = library('feather_debug', DebugSources,
    name_prefix : SharedLibraryPrefix,
    cpp_static_args : ['-DFEATHER_STATIC'],
    cpp_shared_args : ['-DFEATHER_DEBUG_BUILD'],
    include_directories : include_directories('include'),
    dependencies : [CompilerEnabled ? FeatherCompilerDependency : FeatherDependency],
    install : true)
  FeatherDebugDependency = declare_dependency(link_with : FeatherDebugLibrary,
    compile_args : StaticConsumer ? ['-DFEATHER_STATIC'] : [],
    dependencies : [FeatherDependency])
endif

if AotEnabled
  AotRuntimeArgs = [
    '-DFEATHER_STATIC',
    '-DFEATHER_ENABLE_INTERPRETER=0',
    '-DFEATHER_ENABLE_COMPILER=0',
    '-DFEATHER_ENABLE_CUSTOM_SYNTAX=0',
    '-DFEATHER_ENABLE_JIT=0',
    '-DFEATHER_ENABLE_DEBUGGER=0',
    '-DFEATHER_ENABLE_AOT=1',
  ]
  FeatherRuntimeSources = FeatherRuntimeCoreSources + FeatherFfiRuntimeSources + files(
    'src/Aot/FncLoader.cpp',
    'src/Codegen/RuntimeAbi.cpp',
  )
  FeatherRuntimeLibrary = static_library('libfeather_runtime', FeatherRuntimeSources,
    name_prefix : '',
    override_options : ['b_lto=false'],
    cpp_args : AotRuntimeArgs,
    include_directories : include_directories('include'),
    dependencies : RuntimeDependencies + RuntimeSystemDependencies,
    install : true)
  FeatherRuntimeDependency = declare_dependency(link_with : FeatherRuntimeLibrary,
    compile_args : AotRuntimeArgs,
    include_directories : include_directories('include'))
endif
Pkg = import('pkgconfig')
PkgLibraries = [FeatherLibrary]
if InterpreterEnabled
  PkgLibraries += FeatherCodegenLibrary
endif
if CompilerEnabled
  PkgLibraries += FeatherCompilerLibrary
endif
if DebuggerEnabled
  PkgLibraries += FeatherDebugLibrary
endif
# MSVC's import library and Meson's static archive have distinct filenames.
if meson.get_compiler('cpp').get_argument_syntax() == 'msvc'
  PkgExt = LibraryKind == 'static' ? '.a' : '.lib'
  PkgLibraries = ['${libdir}/libfeather' + PkgExt]
  if InterpreterEnabled
    PkgLibraries += '${libdir}/feather_codegen' + PkgExt
  endif
  if CompilerEnabled
    PkgLibraries += '${libdir}/feather_compiler' + PkgExt
  endif
  if DebuggerEnabled
    PkgLibraries += '${libdir}/feather_debug' + PkgExt
  endif
endif
Pkg.generate(libraries : PkgLibraries, filebase : 'feather', name : 'Feather',
  description : 'Embeddable Feather language runtime', version : meson.project_version(),
  libraries_private : RuntimeSystemDependencies)
if LibraryKind == 'both'
  Archive = import('fs').name(FeatherLibrary.get_static_lib().full_path())
  Pkg.generate(libraries : '${libdir}/' + Archive, extra_cflags : '-DFEATHER_STATIC',
    filebase : 'feather-static', name : 'Feather (static)', version : meson.project_version(),
    libraries_private : RuntimeSystemDependencies, description : 'Static Feather language runtime')
endif

SocketSystemDependencies = []
if host_machine.system() == 'windows'
  SocketSystemDependencies += meson.get_compiler('cpp').find_library('ws2_32', required : true)
endif

if get_option('build_cli')
  CliResources = []
  if IsWindows
    Windows = import('windows')
    CliResources = Windows.compile_resources(
      'assets/feather.rc',
      depend_files : files('assets/feather-logo.ico', 'assets/feather-language-logo.ico'),
      include_directories : include_directories('assets'),
    )
  endif
  RunnerSources = files('src/Cli/File.cpp', 'src/Cli/Runner.cpp', 'src/Cli/ModuleLoader.cpp', 'src/Cli/NativeModules.cpp')
  if CompilerEnabled
    FeatherCliSources = files('src/Cli/Main.cpp', 'src/Cli/ExternalLoader.cpp') + RunnerSources + CliResources
    FeatherCliArguments = ['-DFEATHER_CLI_SOURCE_LOADER=1']
    FeatherCliDeps = [FeatherCompilerDependency, NativeLoaderSystemDependency] + SocketSystemDependencies
    if get_option('debugger')
      FeatherCliSources += files('src/Cli/Socket.cpp', 'src/Cli/DebugHost.cpp')
      FeatherCliArguments += '-DFEATHER_CLI_DEBUGGER=1'
      FeatherCliDeps += FeatherDebugDependency
    endif
    FeatherCli = executable('feather', FeatherCliSources, link_args : PgoLinkArgs,
      implicit_include_directories : false, cpp_args : FeatherCliArguments,
      dependencies : FeatherCliDeps,
      install : true)
    AotLoaderSources = []
    if AotEnabled
      subdir('src/Aot')
      FeatherLlvmModule = shared_module('feather_llvm', AotCompilerSources,
        name_prefix : SharedLibraryPrefix,
        dependencies : [FeatherCodegenDependency, LlvmDependency],
        build_by_default : true,
        install : true,
        install_dir : IsWindows ? get_option('bindir') : get_option('libdir'))
    endif
    FeatherCompilerCli = executable('featherc', 'src/Cli/CompilerMain.cpp',
      'src/Cli/File.cpp', 'src/Cli/ExternalLoader.cpp', 'src/Cli/LspServer.cpp', 'src/Cli/NativeModules.cpp', AotLoaderSources,
      cpp_args : '-DFEATHER_CLI_SOURCE_LOADER=1',
      implicit_include_directories : false, link_args : PgoLinkArgs,
      dependencies : [FeatherCompilerDependency, NativeLoaderSystemDependency] + SocketSystemDependencies, install : true)
  endif
  FeatherVmCli = executable('feathervm', 'src/Cli/VmMain.cpp', RunnerSources,
    implicit_include_directories : false, link_args : PgoLinkArgs,
    dependencies : [InterpreterEnabled ? FeatherCodegenDependency : FeatherDependency, NativeLoaderSystemDependency],
    install : true)

  if AotEnabled
    if BuildVmAot
      FeatherVmAotCli = executable('feathervm-aot', 'src/Cli/VmMain.cpp', RunnerSources,
        implicit_include_directories : false,
        dependencies : [FeatherRuntimeDependency, NativeLoaderSystemDependency],
        install : true)
    endif
    FeatherExeMainLibrary = static_library('libfeather_exe_main',
      files('src/Cli/StaticMain.cpp') + RunnerSources,
      name_prefix : '',
      override_options : ['b_lto=false'],
      cpp_args : AotRuntimeArgs,
      implicit_include_directories : false,
      include_directories : include_directories('include'),
      install : true)
  endif

  if DebuggerEnabled
    FeatherDebuggerCli = executable('featherdbg',
      'src/Cli/DebuggerMain.cpp', 'src/Cli/Socket.cpp',
      implicit_include_directories : false,
      dependencies : [FeatherDependency] + SocketSystemDependencies,
      install : true)
  endif
endif

if BuildModules
  subdir('modules')
endif
if CustomSyntaxEnabled
  subdir('syntaxes')
endif
if not get_option('build_cli')
  subdir_done()
endif
if get_option('build_tests')
  subdir('tests')
endif
if CompilerEnabled
  subdir('benchmarks')
endif

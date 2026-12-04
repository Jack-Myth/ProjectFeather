if host_machine.system() == 'windows'
  NativeModuleSuffix = 'dll'
elif host_machine.system() == 'darwin'
  NativeModuleSuffix = 'dylib'
else
  NativeModuleSuffix = 'so'
endif

ThreadsNativeModule = shared_module('threads.felib', 'threads/Threads.cpp',
  name_prefix : '',
  name_suffix : NativeModuleSuffix,
  dependencies : [FeatherDependency, ThreadDependency],
  install : true,
  install_dir : get_option('bindir') / 'modules')

StdioNativeModule = shared_module('stdio.felib', 'stdio/StdIo.cpp',
  'stdio/StdIoModule.cpp',
  name_prefix : '',
  name_suffix : NativeModuleSuffix,
  dependencies : FeatherDependency,
  install : true,
  install_dir : get_option('bindir') / 'modules')

subdir('time')
TimeNativeModule = shared_module('time.felib', TimeModuleSources,
  name_prefix : '',
  name_suffix : NativeModuleSuffix,
  dependencies : FeatherDependency,
  install : true,
  install_dir : get_option('bindir') / 'modules')

subdir('sdl3')
subdir('render2d')

SdlRuntimeDependencies = []
if IsWindows
  SdlSharedTarget = SdlProject.target('SDL3-shared')
  Fs = import('fs')
  SdlRuntimeName = Fs.name(SdlSharedTarget.full_path())
  SdlRuntimeDependencies = [custom_target(SdlRuntimeName,
    input : SdlSharedTarget, output : SdlRuntimeName,
    command : [find_program('powershell.exe'), '-NoProfile', '-ExecutionPolicy', 'Bypass',
      '-File', files('../scripts/copy-build-file.ps1'), '@INPUT@', '@OUTPUT@'],
    build_by_default : true, install : true, install_dir : get_option('bindir') / 'modules')]
endif

if Render2DModuleAvailable
  RenderNativeModule = shared_module('render.felib',
    'render/Module.cpp', 'render/Device.cpp', 'render/Draw.cpp', 'render/Buffers.cpp',
    'render/Pipeline.cpp', 'render/Textures.cpp', 'render/Image.cpp', 'render/Font.cpp', 'render/Text.cpp',
    'render/Mesh.cpp', 'render/Gltf.cpp',
    include_directories : Render2DModuleIncludes,
    cpp_args : Render2DModuleCppArgs,
    name_prefix : '', name_suffix : NativeModuleSuffix,
    dependencies : [FeatherDependency, BgfxDependency, NativeLoaderSystemDependency],
    install : true, install_dir : get_option('bindir') / 'modules')
  Render2DNativeModule = shared_module('render2d.felib',
    Render2DModuleSources,
    name_prefix : '',
    name_suffix : NativeModuleSuffix,
    include_directories : Render2DModuleIncludes,
    cpp_args : Render2DModuleCppArgs,
    dependencies : Render2DModuleDependencies,
    link_depends : SdlRuntimeDependencies,
    install : true,
    install_dir : get_option('bindir') / 'modules')
endif

WindowNativeModule = shared_module('window.felib',
  'window/Window.cpp', 'window/SdlWindow.cpp', 'window/WindowModule.cpp',
  name_prefix : '', name_suffix : NativeModuleSuffix,
  dependencies : [FeatherDependency, Sdl3Dependency], link_depends : SdlRuntimeDependencies,
  install : true, install_dir : get_option('bindir') / 'modules')

subdir('audio')
AudioNativeModule = shared_module('audio.felib', AudioSource,
  name_prefix : '', name_suffix : NativeModuleSuffix,
  dependencies : [FeatherDependency, Sdl3Dependency, OpusFile],
  link_depends : SdlRuntimeDependencies,
  install : true, install_dir : get_option('bindir') / 'modules')

subdir('network')
NetworkNativeModule = shared_module('network.felib', NetworkSources, NetworkEntrySource,
  name_prefix : '', name_suffix : NativeModuleSuffix,
  dependencies : NetworkDependencies,
  install : true, install_dir : get_option('bindir') / 'modules')

TextNativeModule = shared_module('text.felib', 'text/TextModule.cpp',
  dependencies : FeatherDependency, name_prefix : '', name_suffix : NativeModuleSuffix,
  install : true, install_dir : get_option('bindir') / 'modules')

SystemModules = []
SystemModuleTargets = []
ProcessPlatform = IsWindows ? 'process/Windows.cpp' : 'process/Posix.cpp'
foreach Entry : [['math', ['math/Math.cpp', 'math/Random.cpp', 'math/LinearAlgebra.cpp']], ['json', ['json/Json.cpp']], ['os', ['os/Os.cpp']],
                 ['process', ['process/Process.cpp', ProcessPlatform]],
                 ['collections', ['collections/Collections.cpp', 'collections/Algorithms.cpp']]]
  Name = Entry[0]
  Target = shared_module(Name + '.felib', Entry[1],
    dependencies : [FeatherDependency, ThreadDependency], name_prefix : '', name_suffix : NativeModuleSuffix,
    install : true, install_dir : get_option('bindir') / 'modules')
  SystemModules += [[Name, Target]]
  SystemModuleTargets += Target
endforeach

DelegateSource = configure_file(input : '../script_modules/delegate.fe', output : 'delegate.fe',
  copy : true, install : true, install_dir : get_option('bindir') / 'modules')
if not (CompilerEnabled and get_option('build_cli'))
  subdir_done()
endif
DelegateModuleBytecode = custom_target('script-module-delegate', input : DelegateSource, output : 'delegate.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'],
  build_by_default : true, install : true, install_dir : get_option('bindir') / 'modules')

if get_option('build_tests')
  configure_file(input : '../tests/fixtures/helper.fe', output : 'helper.fe', copy : true)
  configure_file(input : '../tests/fixtures/stdio-shadow.fe', output : 'stdio.fe', copy : true)
  HelperBytecode = custom_target('helper-bytecode',
    input : '../tests/fixtures/helper.fe', output : 'helper.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'],
    build_by_default : true)
endif

DeclaredModules = SystemModules + [['time', TimeNativeModule], ['stdio', StdioNativeModule], ['threads', ThreadsNativeModule],
                   ['text', TextNativeModule], ['network', NetworkNativeModule], ['audio', AudioNativeModule],
                   ['window', WindowNativeModule]]
if Render2DModuleAvailable
  DeclaredModules += [['render2d', Render2DNativeModule], ['render', RenderNativeModule]]
endif
NativeDeclarationFiles = []
foreach Entry : DeclaredModules
  NativeDeclarationFiles += custom_target(Entry[0] + '-declarations', input : Entry[1], output : Entry[0] + '.fdecl',
    command : [FeatherCli, 'export-native', Entry[0], '@INPUT@', '@OUTPUT@'],
    depends : SdlRuntimeDependencies, build_by_default : true, install : true,
    install_dir : get_option('bindir') / 'modules')
endforeach

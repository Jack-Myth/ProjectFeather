M1Tests = executable('m1-tests', 'M1.cpp', dependencies : FeatherDependency)
test('bytecode-vm', M1Tests)
M2Tests = executable('m2-tests', 'M2.cpp', dependencies : FeatherDependency)
test('object-dispatch', M2Tests)
IdleTests = executable('idle-tests', 'Idle.cpp', dependencies : FeatherDependency)
test('idle', IdleTests)

if get_option('debugger')
  DapTests = executable('dap-tests', 'Dap.cpp', dependencies : FeatherDependency)
  test('dap-adapter', DapTests)
  SocketTests = executable('socket-tests', 'Socket.cpp', '../src/Cli/Socket.cpp',
    dependencies : [FeatherDependency] + SocketSystemDependencies)
  test('debug-socket-transport', SocketTests)
endif

SsaTests = executable('ssa-ir-tests', 'SsaIr.cpp', dependencies : FeatherDependency)
SsaInputs = CompilerEnabled ? files('../benchmarks/mixed/workloads.fe',
  '../benchmarks/extended/workloads.fe', 'fixtures/aot.fe') : []
test('ssa-ir', SsaTests, args : SsaInputs, timeout : 120)

if not CompilerEnabled
  subdir_done()
endif

ClassTests = executable('class-tests', 'Classes.cpp', dependencies : FeatherDependency)
test('class-dispatch', ClassTests)
ClassCalls = files('fixtures/class-calls.fe')
test('class-calls-interpreter', FeatherCli, args : ['run', '--jit=off', ClassCalls])
if JitEnabled
  test('class-calls-jit', FeatherCli, args : ['run', '--jit=eager', ClassCalls])
endif
if AotEnabled
  ClassCallsNative = custom_target('class-calls-fnc', input : ClassCalls, output : 'class-calls.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('class-calls-aot', FeatherVmCli, args : [ClassCallsNative])
endif
GenericBytecode = custom_target('generics-bytecode', input : 'fixtures/generics.fe', output : 'generics.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'])
test('generic-bytecode', FeatherVmCli, args : [GenericBytecode])
test('generic-source', FeatherCli, args : ['run', meson.current_source_dir() / 'fixtures/generics.fe'])
M3Tests = executable('m3-tests', 'M3.cpp', dependencies : FeatherDependency)
test('gc', M3Tests)
VmGcTests = executable('vm-gc-tests', 'VmGc.cpp', dependencies : FeatherDependency)
VmGcSource = files('fixtures/vm-gc.fe')
test('vm-gc-interpreter', VmGcTests, args : VmGcSource)
if JitEnabled
  test('vm-gc-jit', VmGcTests, args : VmGcSource + ['eager'])
endif
if AotEnabled
  VmGcNative = custom_target('vm-gc-fnc', input : VmGcSource, output : 'vm-gc.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
  test('vm-gc-aot', VmGcTests, args : [VmGcNative])
endif
EmbedTests = executable('embed-tests', 'Embed.cpp', dependencies : [FeatherDependency, ThreadDependency])
test('embed', EmbedTests)
M4Tests = executable('m4-tests', 'M4.cpp', dependencies : FeatherDependency)
test('source-compiler', M4Tests)
QuickTests = executable('quick-tests', 'Quick.cpp', dependencies : FeatherDependency)
test('quick', QuickTests)

test('cli-main-error', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/cli-main-error.fe'],
  expected_fail : true)
test('cli-quick-requires-host', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/cli-quick.fe'],
  expected_fail : true)

# Keep the collision target in the build tree even if the protection regresses.
CompilerInputCopy = configure_file(input : 'fixtures/cli-ok.fe',
  output : 'compiler-input-copy.fe', copy : true)
test('compiler-rejects-input-as-output', FeatherCompilerCli,
  args : [CompilerInputCopy, '-o', CompilerInputCopy], expected_fail : true)

ArtifactTests = executable('artifact-tests', 'Artifact.cpp', dependencies : FeatherDependency)
test('artifact', ArtifactTests)
TypedTests = executable('typed-bytecode-tests', 'TypedBytecode.cpp', dependencies : FeatherDependency)
test('typed-bytecode', TypedTests)

ImportTests = executable('import-tests', 'Import.cpp', dependencies : FeatherDependency)
test('import', ImportTests)
test('cli-multifile-caller-relative', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/nested-root.fe'])
test('cli-multifile-cycle', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/cycle-root.fe'],
  expected_fail : true)

ClassArtifacts = []
foreach Name : ['oop-base', 'oop-main', 'oop-leaf']
  ClassArtifacts += custom_target(Name + '-fbc', input : 'fixtures/' + Name + '.fe', output : Name + '.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : ClassArtifacts, build_by_default : true)
endforeach
test('cli-class-modules', FeatherCli, args : ['run', '--jit=off', meson.current_source_dir() / 'fixtures/oop-main.fe'])
if JitEnabled
  test('class-calls-jit-import', FeatherCli, args : ['run', '--jit=eager', meson.current_source_dir() / 'fixtures/oop-main.fe'])
endif
test('cli-class-bytecode-modules', FeatherVmCli, args : [ClassArtifacts[1]], depends : ClassArtifacts)
if AotEnabled
  OopNative = []
  foreach Name : ['oop-base', 'oop-main']
    OopNative += custom_target(Name + '-fnc', input : 'fixtures/' + Name + '.fe', output : Name + '.fnc',
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], depends : OopNative)
  endforeach
  test('class-calls-aot-import', FeatherVmCli, args : [OopNative[1]], depends : OopNative)
endif
test('cli-transitive-types', FeatherVmCli, args : [ClassArtifacts[2]], depends : ClassArtifacts)

CachedSource = configure_file(
  input : 'fixtures/cache-entry-source.fe',
  output : 'cache-entry.fe',
  copy : true)
CachedBytecode = custom_target('cache-entry-fbc',
  input : 'fixtures/cache-entry-bytecode.fe', output : 'cache-entry.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'],
  build_by_default : true,
  build_always_stale : true)
test('cli-fresh-bytecode-cache', FeatherCli,
  args : ['run', CachedSource], depends : CachedBytecode)
MismatchedSource = configure_file(input : 'fixtures/cli-ok.fe',
  output : 'cache-size.fe', copy : true)
MismatchedBytecode = custom_target('cache-size-fbc',
  input : 'fixtures/cache-entry-source.fe', output : 'cache-size.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'],
  build_by_default : true, build_always_stale : true)
test('cli-bytecode-cache-size-mismatch', FeatherCli,
  args : ['run', MismatchedSource], depends : MismatchedBytecode)
test('cli-vm-rejects-debug-option', FeatherVmCli,
  args : [ClassArtifacts[0], '--wait-debugger'], depends : ClassArtifacts[0],
  expected_fail : true)

StdIoTests = executable('stdio-tests', 'StdIo.cpp', '../modules/stdio/StdIo.cpp',
  dependencies : FeatherDependency)
test('stdio', StdIoTests)
if BuildModules
  WindowTests = executable('window-tests', 'Window.cpp', '../modules/window/Window.cpp',
    dependencies : FeatherDependency)
  WindowBytecode = custom_target('window-bytecode', input : files('fixtures/window.fe'), output : 'window.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles)
  test('window-mock-script', WindowTests, args : [WindowBytecode])
  if JitEnabled
    test('window-mock-jit', WindowTests, args : [WindowBytecode, '--jit'])
  endif
  if AotEnabled
    WindowNative = custom_target('window-mock-fnc', input : WindowBytecode, output : 'window.fnc',
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
    test('window-mock-aot', WindowTests, args : [WindowNative, '--aot'])
  endif
  WindowSurfaceTests = executable('window-surface-tests', 'WindowSurface.cpp',
    '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
    dependencies : [FeatherDependency, Sdl3Dependency, NativeLoaderSystemDependency])
  test('window-surface-dll', WindowSurfaceTests, args : [WindowNativeModule],
    env : {'SDL_VIDEO_DRIVER': 'dummy', 'SDL_AUDIO_DRIVER': 'dummy'})
  SystemHostTests = executable('system-host-tests', 'SystemHost.cpp',
    '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
    dependencies : [FeatherDependency, NativeLoaderSystemDependency])
  test('system-host', SystemHostTests, args : [meson.project_build_root() / 'modules'],
    depends : SystemModuleTargets + [StdioNativeModule, TimeNativeModule, NetworkNativeModule, TextNativeModule])
endif
TimeTests = executable('time-tests', 'Time.cpp',
  '../modules/time/Time.cpp', '../modules/time/Calendar.cpp',
  dependencies : FeatherDependency)
test('time-core', TimeTests)
if BuildModules and RenderModuleAvailable
  RenderHostTests = executable('render-host-tests', 'Render.cpp',
    '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
    dependencies : [FeatherDependency, NativeLoaderSystemDependency])
  FontFixture = meson.project_source_root() / 'subprojects/bgfx-cmake/bgfx/examples/runtime/font/droidsans.ttf'
  test('render-host', RenderHostTests, args : [meson.project_build_root() / 'modules', FontFixture], depends : NativeDeclarationFiles)
  RenderSource = files('fixtures/render.fe')
  RenderBytecode = custom_target('render-bytecode', input : RenderSource, output : 'render.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
  ShaderDir = meson.project_source_root() / 'subprojects/bgfx-cmake/bgfx/examples/runtime/shaders/dxbc'
  if IsWindows
    SystemTtc = 'C:/Windows/Fonts/msyh.ttc'
    TextFont = Fs.is_file(SystemTtc) ? SystemTtc : FontFixture
    TextFace = Fs.is_file(SystemTtc) ? '1' : '0'
    test('render-text-d3d11', FeatherCli,
      args : ['run', files('fixtures/render-text-d3d11.fe'), '--', TextFont, TextFace],
      depends : NativeDeclarationFiles, suite : 'graphics', is_parallel : false)
  endif
  ShaderArgs = ['--', ShaderDir / 'vs_cubes.bin', ShaderDir / 'fs_cubes.bin', FontFixture, meson.current_source_dir() / 'fixtures/render']
  test('render-source', FeatherCli, args : ['run', RenderSource] + ShaderArgs, depends : NativeDeclarationFiles,
    env : {'SDL_VIDEO_DRIVER': 'dummy'})
  test('render-bytecode', FeatherVmCli, args : [RenderBytecode] + ShaderArgs, depends : NativeDeclarationFiles,
    env : {'SDL_VIDEO_DRIVER': 'dummy'})
endif
ModuleLoaderTests = executable('module-loader-tests', 'ModuleLoader.cpp',
  '../src/Cli/File.cpp', '../src/Cli/ModuleLoader.cpp', '../src/Cli/NativeModules.cpp',
  cpp_args : '-DFEATHER_CLI_SOURCE_LOADER=1',
  dependencies : [FeatherDependency, NativeLoaderSystemDependency])
test('module-loader-relative-id', ModuleLoaderTests,
  args : [meson.current_source_dir() / 'fixtures/multi-root.fe'])
if get_option('debugger')
  BudgetTests = executable('budget-tests', 'Budget.cpp', dependencies : FeatherDependency)
  test('budget', BudgetTests)
endif

DiagnosticsTests = executable('diagnostics-tests', 'Diagnostics.cpp', dependencies : FeatherDependency)
test('runtime-diagnostics', DiagnosticsTests)

if get_option('debugger')
  DebugTests = executable('debug-tests', 'Debug.cpp', dependencies : FeatherDependency)
  test('debug-protocol', DebugTests)
endif

MultimoduleTests = executable('multimodule-tests', 'Multimodule.cpp', dependencies : FeatherDependency)
test('multimodule', MultimoduleTests)

ByteTests = executable('byte-tests', 'Byte.cpp', '../modules/stdio/StdIo.cpp',
  dependencies : FeatherDependency)
test('byte', ByteTests, args : [meson.current_build_dir() / 'byte-test.bin'])

GetTypeTests = executable('get-type-tests', 'GetType.cpp', dependencies : FeatherDependency)
test('get-type', GetTypeTests)
# Contract checking retains call frames, while the training workload requires tail-call reuse.
if not get_option('type_contracts').enable_auto_if(get_option('buildtype') == 'debug').enabled()
  test('modern-feature-smoke', FeatherCli,
    args : ['run', meson.project_source_root() / 'benchmarks/pgo/features.fe'])
endif

AnonymousFunctionTests = executable('anonymous-function-tests', 'AnonymousFunction.cpp', dependencies : FeatherDependency)
test('anonymous-function', AnonymousFunctionTests)

CoreSyntax = files('fixtures/core-syntax.fe')
test('core-syntax-interpreter', FeatherCli, args : ['run', '--jit=off', CoreSyntax])
CoreBytecode = custom_target('core-syntax-fbc', input : CoreSyntax, output : 'core-syntax.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'])
test('core-syntax-bytecode', FeatherVmCli, args : ['--jit=off', CoreBytecode])
if JitEnabled
  test('core-syntax-jit', FeatherCli, args : ['run', '--jit=eager', CoreSyntax])
endif
if AotEnabled
  CoreNative = custom_target('core-syntax-fnc', input : CoreBytecode, output : 'core-syntax.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('core-syntax-aot', FeatherVmCli, args : ['--jit=off', CoreNative])
endif

NestedSource = files('fixtures/nested-types.fe')
test('nested-types-interpreter', FeatherCli, args : ['run', '--jit=off', NestedSource])
NestedImages = []
foreach Name : ['nested-types', 'nested-library']
  NestedImages += custom_target(Name + '-fbc', input : 'fixtures/' + Name + '.fe', output : Name + '.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'])
endforeach
test('nested-types-bytecode', FeatherVmCli, args : ['--jit=off', NestedImages[0]], depends : NestedImages)
if JitEnabled
  test('nested-types-jit', FeatherVmCli, args : ['--jit=eager', NestedImages[0]], depends : NestedImages)
endif
if AotEnabled
  NestedNative = custom_target('nested-types-fnc', input : NestedImages[0], output : 'nested-types.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  NestedLibraryNative = custom_target('nested-library-fnc', input : NestedImages[1], output : 'nested-library.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('nested-types-aot', FeatherVmCli, args : ['--jit=off', NestedNative], depends : NestedLibraryNative)
endif

StringSource = files('fixtures/strings.fe')
test('string-interpreter', FeatherCli, args : ['run', '--jit=off', StringSource])
if JitEnabled
  test('string-jit', FeatherCli, args : ['run', '--jit=eager', StringSource])
endif
if AotEnabled
  StringNative = custom_target('string-fnc', input : StringSource, output : 'strings.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
  test('string-aot', FeatherVmCli, args : ['--jit=off', StringNative])
endif

ExceptionSource = files('fixtures/exceptions.fe')
test('exception-source', FeatherCli, args : ['run', ExceptionSource])
ExceptionBytecode = custom_target('exception-bytecode', input : ExceptionSource, output : 'exceptions.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
test('exception-bytecode', FeatherVmCli, args : [ExceptionBytecode])

if JitEnabled
  JitTests = executable('jit-tests', 'Jit.cpp', 'JitRegisters.cpp', dependencies : FeatherDependency,
    include_directories : JitIncludes, link_with : JitLibraries, cpp_args : JitArguments)
  test('jit-equivalence', JitTests, args : files('fixtures/aot.fe'))
  foreach Mode : ['off', 'auto', 'eager']
    test('jit-source-' + Mode, FeatherCli, args : ['run', '--jit=' + Mode, ExceptionSource])
    test('jit-bytecode-' + Mode, FeatherVmCli, args : ['--jit=' + Mode, ExceptionBytecode])
    test('jit-import-' + Mode, FeatherCli,
      args : ['run', '--jit=' + Mode, meson.current_source_dir() / 'fixtures/oop-main.fe'])
  endforeach
endif

if AotEnabled
  AotFixture = custom_target('aot-fixture', input : 'fixtures/aot.fe', output : 'fixture.fnc', build_by_default : true,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  AotTests = executable('aot-tests', 'Aot.cpp', dependencies : FeatherDependency)
  test('aot-equivalence', AotTests, args : [AotFixture])
endif

if not BuildModules
  subdir_done()
endif

ExportOnlyFixture = shared_module('exportonly.felib', 'NativeExportOnly.cpp',
  name_prefix : '', name_suffix : NativeModuleSuffix, dependencies : FeatherDependency)
GenericDeclaration = custom_target('generic-declaration', output : 'generic-export.fdecl',
  command : [FeatherCli, 'export-native', 'exportonly', ExportOnlyFixture, '@OUTPUT@'])
GenericTests = executable('generic-tests', 'Generics.cpp', dependencies : FeatherDependency)
test('generic-contracts', GenericTests, args : [GenericDeclaration])
if JitEnabled
  test('nested-native-jit', GenericTests, args : [GenericDeclaration, '--jit'])
endif
if AotEnabled
  NestedSdkBytecode = custom_target('nested-native-fbc', input : GenericDeclaration, output : 'nested-native.fbc',
    command : [GenericTests, '@INPUT@', '--emit', '@OUTPUT@'])
  NestedSdkNative = custom_target('nested-native-fnc', input : NestedSdkBytecode, output : 'nested-native.fnc',
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('nested-native-aot', GenericTests, args : [GenericDeclaration, '--aot', NestedSdkNative])
endif
test('native-export-only', FeatherCli, args : ['export-native', 'exportonly', ExportOnlyFixture,
  meson.current_build_dir() / 'exportonly.fdecl'])

test('cli-threads-source', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/threads-root.fe'],
  depends : [ThreadsNativeModule, StdioNativeModule])
ThreadArtifacts = []
foreach Name : ['threads-root', 'threads-jobs', 'threads-messages']
  ThreadArtifacts += custom_target(Name + '-fbc', depends : NativeDeclarationFiles,
    input : 'fixtures/' + Name + '.fe', output : Name + '.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'],
    build_by_default : true)
endforeach
test('cli-threads-bytecode', FeatherVmCli, args : [ThreadArtifacts[0]],
  depends : ThreadArtifacts + [ThreadsNativeModule, StdioNativeModule])

CollectionsSource = files('fixtures/collections.fe')
CollectionsBytecode = custom_target('collections-bytecode', input : CollectionsSource, output : 'collections.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
test('collections-source', FeatherCli, args : ['run', CollectionsSource], depends : NativeDeclarationFiles)
test('collections-bytecode', FeatherVmCli, args : [CollectionsBytecode], depends : NativeDeclarationFiles)
CollectionsTests = executable('collections-tests', 'Collections.cpp', '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
  dependencies : [FeatherDependency, NativeLoaderSystemDependency])
test('collections-gc-and-types', CollectionsTests, args : [meson.project_build_root() / 'modules'], depends : NativeDeclarationFiles)

MathTimeSource = files('fixtures/math-time.fe')
MathTimeBytecode = custom_target('math-time-bytecode', input : MathTimeSource, output : 'math-time.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
test('math-time-source', FeatherCli, args : ['run', MathTimeSource], depends : NativeDeclarationFiles)
test('math-time-bytecode', FeatherVmCli, args : [MathTimeBytecode], depends : NativeDeclarationFiles)

SystemTestSource = files('fixtures/system-library.fe')
SystemTestBytecode = custom_target('system-library-bytecode', depends : NativeDeclarationFiles,
  input : SystemTestSource, output : 'system-library.fbc', build_by_default : true,
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'])
foreach Mode : ['source', 'bytecode', 'vm']
  Driver = Mode == 'vm' ? FeatherVmCli : FeatherCli
  Prefix = Mode == 'vm' ? [] : ['run']
  Script = Mode == 'source' ? SystemTestSource : [SystemTestBytecode]
  test('system-library-' + Mode, Driver,
    args : Prefix + Script + ['--', Mode, Driver] + Script,
    workdir : meson.current_build_dir(), depends : NativeDeclarationFiles)
endforeach

test('cli-multifile-source', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/multi-root.fe'], depends : [StdioNativeModule, TimeNativeModule, TextNativeModule])

MultiArtifacts = []
foreach Name : ['multi-root', 'math', 'util']
  MultiArtifacts += custom_target(Name + '-fbc', input : 'fixtures/' + Name + '.fe', output : Name + '.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
endforeach
ModuleDependencies = [HelperBytecode, StdioNativeModule, TimeNativeModule, TextNativeModule]
test('cli-multifile-bytecode', FeatherVmCli, args : [MultiArtifacts[0]],
  depends : MultiArtifacts + ModuleDependencies)
test('cli-run-bytecode', FeatherCli, args : ['run', MultiArtifacts[0]],
  depends : MultiArtifacts + ModuleDependencies)

NetworkTests = executable('network-tests', 'Network.cpp', NetworkSources,
  '../modules/stdio/StdIo.cpp', '../modules/time/Time.cpp', '../modules/time/Calendar.cpp',
  include_directories : include_directories('../modules/network'),
  dependencies : NetworkDependencies)
test('network-loopback', NetworkTests, timeout : 30)
test('cli-network-udp', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/network-udp.fe'],
  depends : [NetworkNativeModule, TimeNativeModule])
test('cli-network-tcp', FeatherCli,
  args : ['run', meson.current_source_dir() / 'fixtures/network-tcp.fe'],
  depends : [NetworkNativeModule, TimeNativeModule])

test('cli-anonymous-function', FeatherCli, args : ['run', files('fixtures/anonymous-function.fe')], depends : StdioNativeModule)
AnonymousFunctionBytecode = custom_target('anonymous-function-bytecode', depends : NativeDeclarationFiles, input : 'fixtures/anonymous-function.fe', output : 'anonymous-function.fbc', command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
test('cli-anonymous-function-bytecode', FeatherVmCli, args : [AnonymousFunctionBytecode], depends : [StdioNativeModule, AnonymousFunctionBytecode])

DelegateTestSource = files('fixtures/delegate.fe')
test('cli-delegate', FeatherCli, args : ['run', DelegateTestSource])
DelegateTestBytecode = custom_target('delegate-test-bytecode',
  input : DelegateTestSource, output : 'delegate-test.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
test('cli-delegate-bytecode', FeatherVmCli, args : [DelegateTestBytecode], depends : DelegateModuleBytecode)

if JitEnabled
  test('jit-workers-eager', FeatherVmCli, args : ['--jit=eager', ThreadArtifacts[0]],
    depends : ThreadArtifacts + [ThreadsNativeModule, StdioNativeModule])
endif

if AotEnabled
  PowerShell = find_program('pwsh', 'powershell', required : false)
  if PowerShell.found()
    AotInvalid = shared_module('aot-wrong-abi', 'AotInvalid.cpp', include_directories : include_directories('../include'))
    test('aot-artifacts', PowerShell, args : ['-NoProfile', '-ExecutionPolicy', 'Bypass',
      '-File', files('AotCli.ps1'), FeatherCompilerCli, FeatherCli, FeatherVmCli, AotInvalid] + (StaticConsumer ? [] : [FeatherLibrary]),
      depends : [StdioNativeModule] + NativeDeclarationFiles, timeout : 90)
  endif
endif

configure_file(input : 'fixtures/audio-test.wav', output : 'audio-test.wav', copy : true)
configure_file(input : 'fixtures/audio-test.opus', output : 'audio-test.opus', copy : true)
AudioTestSource = files('fixtures/audio-test.fe')
AudioTestBytecode = custom_target('audio-test-bytecode',
  input : AudioTestSource, output : 'audio-test.fbc', depends : NativeDeclarationFiles,
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
AudioTestEnv = {'SDL_AUDIO_DRIVER': 'dummy'}
test('cli-audio-bytecode', FeatherVmCli, args : [AudioTestBytecode],
  env : AudioTestEnv, workdir : meson.current_build_dir(),
  depends : [AudioNativeModule, StdioNativeModule, TimeNativeModule, DelegateModuleBytecode])

ViewSource = files('fixtures/stdio-view.fe')
test('stdio-view-interpreter', FeatherCli, args : ['run', '--jit=off', ViewSource], depends : NativeDeclarationFiles)
if JitEnabled
  test('stdio-view-jit', FeatherCli, args : ['run', '--jit=eager', ViewSource], depends : NativeDeclarationFiles)
endif
if AotEnabled
  ViewNative = custom_target('stdio-view-fnc', input : ViewSource, output : 'stdio-view.fnc',
    depends : NativeDeclarationFiles, command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('stdio-view-aot', FeatherVmCli, args : ['--jit=off', ViewNative], depends : StdioNativeModule)
endif
test('cli-removed-ffi-module', FeatherCli, args : ['run', files('fixtures/removed-ffi.fe')], should_fail : true)
if FfiEnabled
  FfiFixture = shared_library('ffi-fixture', 'FfiFixture.cpp',
    include_directories : include_directories('../include'), name_prefix : '', install : false)
  FfiConfig = configuration_data()
  FfiConfig.set('FFI_FIXTURE', './' + import('fs').name(FfiFixture.full_path()))
  FfiGcSource = configure_file(input : 'fixtures/ffi-gc.fe', output : 'ffi-gc.fe', configuration : FfiConfig)
  FfiGc = executable('ffi-gc-tests', 'FfiGc.cpp', dependencies : FeatherDependency)
  test('ffi-gc-interpreter', FfiGc, args : [FfiGcSource], workdir : meson.current_build_dir(), depends : FfiFixture)
  if JitEnabled
    test('ffi-gc-jit', FfiGc, args : [FfiGcSource, 'eager'], workdir : meson.current_build_dir(), depends : FfiFixture)
  endif
  if AotEnabled
    FfiGcNative = custom_target('ffi-gc-fnc', input : FfiGcSource, output : 'ffi-gc.fnc',
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
    test('ffi-gc-aot', FfiGc, args : [FfiGcNative], workdir : meson.current_build_dir(), depends : FfiFixture)
  endif
  FfiSource = configure_file(input : 'fixtures/ffi.fe', output : 'ffi.fe', configuration : FfiConfig)
  FfiBytecode = custom_target('ffi-bytecode', depends : NativeDeclarationFiles, input : FfiSource, output : 'ffi.fbc', build_by_default : true,
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'])
  test('ffi-source', FeatherCli, args : ['run', FfiSource],
    workdir : meson.current_build_dir(), depends : [FfiFixture, TextNativeModule, StdioNativeModule])
  if JitEnabled
    test('jit-ffi-eager', FeatherVmCli, args : ['--jit=eager', FfiBytecode],
      workdir : meson.current_build_dir(), depends : [FfiFixture, TextNativeModule, StdioNativeModule])
  endif
  if AotEnabled
    FfiNative = custom_target('ffi-test-fnc', input : FfiBytecode, output : 'ffi.fnc', build_by_default : true,
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
    test('aot-ffi', FeatherVmCli, args : [FfiNative], workdir : meson.current_build_dir(),
      depends : [FfiFixture, TextNativeModule, StdioNativeModule])
  endif
  test('ffi-bytecode', FeatherVmCli, args : ['--jit=off', FfiBytecode],
    workdir : meson.current_build_dir(), depends : [FfiFixture, TextNativeModule, StdioNativeModule])
endif

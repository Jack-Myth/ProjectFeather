TestOptions = ['b_lto=false', 'optimization=0']
TestLinkArgs = []
if meson.get_compiler('cpp').get_id() == 'msvc' and StaticConsumer and get_option('b_lto')
  # libfeather contains /GL objects. Request LTCG up front so LINK does not restart.
  TestLinkArgs += '/LTCG'
endif

TestCases = ['M1', 'M2', 'Idle', 'SsaIr']
TestSources = []
if get_option('debugger')
  TestCases += 'Dap'
endif
if CompilerEnabled
  TestCases += [
    'AnonymousFunction', 'Artifact', 'Byte', 'Classes', 'Diagnostics', 'Embed', 'GetType',
    'Import', 'M3', 'M4', 'Multimodule', 'Quick', 'StdIo', 'Time', 'TypedBytecode', 'VmGc',
  ]
  TestSources += files('../modules/stdio/StdIo.cpp', '../modules/time/Time.cpp', '../modules/time/Calendar.cpp')
  if CustomSyntaxEnabled
    TestCases += 'CustomSyntax'
  endif
  if get_option('debugger')
    TestCases += ['Budget', 'Debug']
  endif
  if JitEnabled
    TestCases += 'Jit'
    TestSources += files('JitRegisters.cpp')
  endif
  if AotEnabled
    TestCases += 'Aot'
  endif
  if BuildModules
    TestCases += ['Generics', 'Window']
    TestSources += files('../modules/window/Window.cpp')
    if FfiEnabled
      TestCases += 'FfiGc'
    endif
  endif
endif

TestEntries = []
foreach Case : TestCases
  TestSources += files(Case + '.cpp')
  TestEntries += 'FEATHER_TEST(' + Case + ')'
endforeach
configure_file(input : 'TestCases.inc.in', output : 'TestCases.inc',
  configuration : {'TEST_ENTRIES': '\n'.join(TestEntries)})
TestDependencies = [FeatherDependency, ThreadDependency]
if InterpreterEnabled
  TestDependencies += FeatherCodegenDependency
endif
if CompilerEnabled
  TestDependencies += FeatherCompilerDependency
endif
if get_option('debugger')
  TestDependencies += FeatherDebugDependency
endif
FeatherTests = executable('feather-tests', 'TestRunner.cpp', TestSources,
  dependencies : TestDependencies, include_directories : JitIncludes,
  cpp_args : JitArguments, link_with : JitLibraries, link_args : TestLinkArgs,
  override_options : TestOptions)

test('bytecode-vm', FeatherTests, args : ['M1'])
test('object-dispatch', FeatherTests, args : ['M2'])
test('idle', FeatherTests, args : ['Idle'])

if get_option('debugger')
  test('dap-adapter', FeatherTests, args : ['Dap'])
  SocketTests = executable('socket-tests', 'Socket.cpp', '../src/Cli/Socket.cpp',
    override_options : TestOptions, dependencies : [ThreadDependency] + SocketSystemDependencies)
  test('debug-socket-transport', SocketTests)
endif

SsaInputs = CompilerEnabled ? files('../benchmarks/mixed/workloads.fe',
  '../benchmarks/extended/workloads.fe', 'fixtures/aot.fe') : []
test('ssa-ir', FeatherTests, args : ['SsaIr'] + SsaInputs, timeout : 120)

if not CompilerEnabled
  subdir_done()
endif

test('class-dispatch', FeatherTests, args : ['Classes'])
ClassCalls = files('fixtures/class-calls.fe')
test('class-calls-interpreter', FeatherCli, args : ['run', '--jit=off', ClassCalls])
if JitEnabled
  test('class-calls-jit', FeatherCli, args : ['run', '--jit=eager', ClassCalls])
endif
if AotEnabled
  RunBuiltExe = IsWindows ? find_program('cmd') : find_program('sh')
  RunBuiltExePrefix = IsWindows ? ['/c'] : ['-c', 'exec "$1"', '_']
  ClassCallsNative = custom_target('class-calls-fnc', input : ClassCalls, output : 'class-calls.fnc',
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('class-calls-aot', FeatherVmCli, args : [ClassCallsNative])
  if BuildVmAot
    test('class-calls-aot-runtime', FeatherVmAotCli, args : [ClassCallsNative])
  endif
  ClassCallsExe = custom_target('class-calls-exe', input : ClassCalls, output : 'class-calls-aot.exe',
    depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule],
    command : [FeatherCompilerCli, '--build-standalone', '@INPUT@', '-o', '@OUTPUT@', '--runtime-dir', meson.project_build_root()])
  test('class-calls-exe', RunBuiltExe, args : RunBuiltExePrefix + [ClassCallsExe], depends : ClassCallsExe)
endif
GenericBytecode = custom_target('generics-bytecode', input : 'fixtures/generics.fe', output : 'generics.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'])
test('generic-bytecode', FeatherVmCli, args : [GenericBytecode])
test('generic-source', FeatherCli, args : ['run', meson.current_source_dir() / 'fixtures/generics.fe'])
test('gc', FeatherTests, args : ['M3'])
VmGcSource = files('fixtures/vm-gc.fe')
test('vm-gc-interpreter', FeatherTests, args : ['VmGc'] + VmGcSource)
if JitEnabled
  test('vm-gc-jit', FeatherTests, args : ['VmGc'] + VmGcSource + ['eager'])
endif
if AotEnabled
  VmGcNative = custom_target('vm-gc-fnc', input : VmGcSource, output : 'vm-gc.fnc',
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
  test('vm-gc-aot', FeatherTests, args : ['VmGc', VmGcNative])
endif
test('embed', FeatherTests, args : ['Embed'])
test('source-compiler', FeatherTests, args : ['M4'])
test('quick', FeatherTests, args : ['Quick'])
if CustomSyntaxEnabled
  VbGrammar = files('../syntaxes/vb.fgrammar')
  PyGrammar = files('../syntaxes/py.fgrammar')
  test('custom-syntax', FeatherTests, args : ['CustomSyntax'] + VbGrammar + PyGrammar)
  test('custom-syntax-cli-vb', FeatherCli,
    args : ['run', files('fixtures/syntax/demo-vb.fe')])
  test('custom-syntax-cli-py', FeatherCli,
    args : ['run', files('fixtures/syntax/demo-py.fe')])
  test('custom-syntax-cli-lisp', FeatherCli,
    args : ['run', files('fixtures/syntax/demo-lisp.fe')])
  test('custom-syntax-cli-epl', FeatherCli,
    args : ['run', files('fixtures/syntax/demo-epl.fe')])
  test('custom-syntax-cli-lua', FeatherCli,
    args : ['run', files('fixtures/syntax/demo-lua.fe')])
  test('custom-syntax-cli-verse', FeatherCli,
    args : ['run', files('fixtures/syntax/demo-verse.fe')])
  test('custom-syntax-mixed-cli', FeatherCli,
    args : ['run', files('fixtures/syntax/mixed-py.fe')])
endif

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

test('artifact', FeatherTests, args : ['Artifact'])
test('typed-bytecode', FeatherTests, args : ['TypedBytecode'])

test('import', FeatherTests, args : ['Import'])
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
  test('class-calls-jit-import-profile', FeatherCli, args : ['run', '--jit=auto', files('fixtures/import-method-profile.fe')])
endif
test('cli-class-bytecode-modules', FeatherVmCli, args : [ClassArtifacts[1]], depends : ClassArtifacts)
if AotEnabled
  OopNative = []
  foreach Name : ['oop-base', 'oop-main']
    OopNative += custom_target(Name + '-fnc', input : 'fixtures/' + Name + '.fe', output : Name + '.fnc',
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], depends : OopNative + [FeatherLlvmModule])
  endforeach
  test('class-calls-aot-import', FeatherVmCli, args : [OopNative[1]], depends : OopNative)
  if BuildVmAot
    test('class-calls-aot-import-runtime', FeatherVmAotCli, args : [OopNative[1]], depends : OopNative)
  endif
  OopMainExe = custom_target('oop-main-exe', input : 'fixtures/oop-main.fe', output : 'oop-main-aot.exe',
    depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule],
    command : [FeatherCompilerCli, '--build-standalone', '@INPUT@', '-o', '@OUTPUT@', '--runtime-dir', meson.project_build_root()])
  test('oop-main-exe', RunBuiltExe, args : RunBuiltExePrefix + [OopMainExe], depends : OopMainExe)
  NestedRootExe = custom_target('nested-root-exe', input : 'fixtures/nested-root.fe', output : 'nested-root-aot.exe',
    depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule],
    command : [FeatherCompilerCli, '--build-standalone', '@INPUT@', '-o', '@OUTPUT@', '--runtime-dir', meson.project_build_root()])
  test('nested-root-exe', RunBuiltExe, args : RunBuiltExePrefix + [NestedRootExe], depends : NestedRootExe)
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

test('stdio', FeatherTests, args : ['StdIo'])
if BuildModules
  WindowBytecode = custom_target('window-bytecode', input : files('fixtures/window.fe'), output : 'window.fbc',
    command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles)
  test('window-mock-script', FeatherTests, args : ['Window', WindowBytecode])
  if JitEnabled
    test('window-mock-jit', FeatherTests, args : ['Window', WindowBytecode, '--jit'])
  endif
  if AotEnabled
    WindowNative = custom_target('window-mock-fnc', input : WindowBytecode, output : 'window.fnc',
      depends : FeatherLlvmModule,
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
    test('window-mock-aot', FeatherTests, args : ['Window', WindowNative, '--aot'])
  endif
  WindowSurfaceTests = executable('window-surface-tests', 'WindowSurface.cpp',
    '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
    override_options : TestOptions, link_args : TestLinkArgs,
    dependencies : [FeatherCompilerDependency, Sdl3Dependency, NativeLoaderSystemDependency])
  test('window-surface-dll', WindowSurfaceTests, args : [WindowNativeModule],
    env : {'SDL_VIDEO_DRIVER': 'dummy', 'SDL_AUDIO_DRIVER': 'dummy'})
  SystemHostTests = executable('system-host-tests', 'SystemHost.cpp',
    '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
    override_options : TestOptions, link_args : TestLinkArgs,
    dependencies : [FeatherCompilerDependency, NativeLoaderSystemDependency])
  test('system-host', SystemHostTests, args : [meson.project_build_root() / 'modules'],
    depends : SystemModuleTargets + [StdioNativeModule, TimeNativeModule, NetworkNativeModule, TextNativeModule])
endif
test('time-core', FeatherTests, args : ['Time'])
if BuildModules and RenderModuleAvailable
  RenderHostTests = executable('render-host-tests', 'Render.cpp',
    '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
    override_options : TestOptions, link_args : TestLinkArgs,
    dependencies : [FeatherCompilerDependency, NativeLoaderSystemDependency])
  FontFixture = meson.project_source_root() / 'subprojects/bgfx-cmake/bgfx/examples/runtime/font/droidsans.ttf'
  test('render-host', RenderHostTests, args : [meson.project_build_root() / 'modules', FontFixture], depends : NativeDeclarationFiles)
  test('image-export', FeatherCli, args : ['run', files('fixtures/image-export.fe'), '--',
    meson.current_build_dir() / 'image-export.png'], depends : NativeDeclarationFiles)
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
  '../src/Cli/File.cpp', '../src/Cli/ExternalLoader.cpp', '../src/Cli/ModuleLoader.cpp', '../src/Cli/NativeModules.cpp',
  cpp_args : '-DFEATHER_CLI_SOURCE_LOADER=1',
  override_options : TestOptions, link_args : TestLinkArgs,
  dependencies : [FeatherCompilerDependency, NativeLoaderSystemDependency] + SocketSystemDependencies)
test('module-loader-relative-id', ModuleLoaderTests,
  args : [meson.current_source_dir() / 'fixtures/multi-root.fe'])
if get_option('debugger')
  test('budget', FeatherTests, args : ['Budget'])
endif

test('runtime-diagnostics', FeatherTests, args : ['Diagnostics'])

if get_option('debugger')
  test('debug-protocol', FeatherTests, args : ['Debug'])
endif

test('multimodule', FeatherTests, args : ['Multimodule'])

test('byte', FeatherTests, args : ['Byte', meson.current_build_dir() / 'byte-test.bin'])

test('get-type', FeatherTests, args : ['GetType'])
# Contract checking retains call frames, while the training workload requires tail-call reuse.
if not get_option('type_contracts').enable_auto_if(get_option('buildtype') == 'debug').enabled()
  test('modern-feature-smoke', FeatherCli,
    args : ['run', meson.project_source_root() / 'benchmarks/pgo/features.fe'])
endif

test('anonymous-function', FeatherTests, args : ['AnonymousFunction'])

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
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('core-syntax-aot', FeatherVmCli, args : ['--jit=off', CoreNative])
  if BuildVmAot
    test('core-syntax-aot-runtime', FeatherVmAotCli, args : [CoreNative])
    test('aot-runtime-rejects-fbc', FeatherVmAotCli, args : [CoreBytecode], should_fail : true)
  endif
  CoreSyntaxExe = custom_target('core-syntax-exe', input : CoreSyntax, output : 'core-syntax-aot.exe',
    depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule],
    command : [FeatherCompilerCli, '--build-standalone', '@INPUT@', '-o', '@OUTPUT@', '--runtime-dir', meson.project_build_root()])
  test('core-syntax-exe', RunBuiltExe, args : RunBuiltExePrefix + [CoreSyntaxExe], depends : CoreSyntaxExe)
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
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  NestedLibraryNative = custom_target('nested-library-fnc', input : NestedImages[1], output : 'nested-library.fnc',
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('nested-types-aot', FeatherVmCli, args : ['--jit=off', NestedNative], depends : NestedLibraryNative)
  if BuildVmAot
    test('nested-types-aot-runtime', FeatherVmAotCli, args : [NestedNative], depends : NestedLibraryNative)
  endif
  NestedTypesExe = custom_target('nested-types-exe', input : NestedSource, output : 'nested-types-aot.exe',
    depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule],
    command : [FeatherCompilerCli, '--build-standalone', '@INPUT@', '-o', '@OUTPUT@', '--runtime-dir', meson.project_build_root()])
  test('nested-types-exe', RunBuiltExe, args : RunBuiltExePrefix + [NestedTypesExe], depends : NestedTypesExe)
endif

StringSource = files('fixtures/strings.fe')
test('string-interpreter', FeatherCli, args : ['run', '--jit=off', StringSource])
if JitEnabled
  test('string-jit', FeatherCli, args : ['run', '--jit=eager', StringSource])
endif
if AotEnabled
  StringNative = custom_target('string-fnc', input : StringSource, output : 'strings.fnc',
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
  test('string-aot', FeatherVmCli, args : ['--jit=off', StringNative])
  if BuildVmAot
    test('string-aot-runtime', FeatherVmAotCli, args : [StringNative])
  endif
  StringExe = custom_target('string-exe', input : StringSource, output : 'strings-aot.exe',
    depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule],
    command : [FeatherCompilerCli, '--build-standalone', '@INPUT@', '-o', '@OUTPUT@', '--runtime-dir', meson.project_build_root()])
  test('string-exe', RunBuiltExe, args : RunBuiltExePrefix + [StringExe], depends : StringExe)
endif

ExceptionSource = files('fixtures/exceptions.fe')
test('exception-source', FeatherCli, args : ['run', ExceptionSource])
ExceptionBytecode = custom_target('exception-bytecode', input : ExceptionSource, output : 'exceptions.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
test('exception-bytecode', FeatherVmCli, args : [ExceptionBytecode])

if JitEnabled
  test('jit-equivalence', FeatherTests, args : ['Jit'] + files('fixtures/aot.fe'))
  foreach Mode : ['off', 'auto', 'eager']
    test('nested-tail-visit-' + Mode, FeatherCli,
      args : ['run', '--jit=' + Mode, files('fixtures/nested-tail-visit.fe')])
    test('jit-source-' + Mode, FeatherCli, args : ['run', '--jit=' + Mode, ExceptionSource])
    test('jit-bytecode-' + Mode, FeatherVmCli, args : ['--jit=' + Mode, ExceptionBytecode])
    test('jit-import-' + Mode, FeatherCli,
      args : ['run', '--jit=' + Mode, meson.current_source_dir() / 'fixtures/oop-main.fe'])
  endforeach
endif

if AotEnabled
  GuardImage = custom_target('guard-bytecode', input : 'fixtures/aot.fe', output : ['guard.fbc', 'guard.fbs'],
    command : [FeatherTests, 'Aot', 'prepare', '@INPUT@', '@OUTPUT0@', '@OUTPUT1@'])
  AotFixture = custom_target('aot-fixture', input : GuardImage[0], output : 'fixture.fnc', build_by_default : true,
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '--keep-bytecode', '@INPUT@', '-o', '@OUTPUT@'])
  AotPureFixture = custom_target('aot-fixture-pure', input : GuardImage[0], output : 'fixture-pure.fnc',
    depends : FeatherLlvmModule,
    build_by_default : true, command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('aot-equivalence', FeatherTests, args : ['Aot', AotFixture, GuardImage[1], AotPureFixture])
  if BuildVmAot
    test('aot-runtime-rejects-keep-bytecode', FeatherVmAotCli, args : [AotFixture], should_fail : true)
  endif
endif

if not BuildModules
  subdir_done()
endif

ExportOnlyFixture = shared_module('exportonly.felib', 'NativeExportOnly.cpp',
  name_prefix : '', name_suffix : NativeModuleSuffix, dependencies : FeatherDependency)
GenericDeclaration = custom_target('generic-declaration', output : 'generic-export.fdecl',
  command : [FeatherCli, 'export-native', 'exportonly', ExportOnlyFixture, '@OUTPUT@'])
test('generic-contracts', FeatherTests, args : ['Generics', GenericDeclaration])
if JitEnabled
  test('nested-native-jit', FeatherTests, args : ['Generics', GenericDeclaration, '--jit'])
endif
if AotEnabled
  NestedSdkBytecode = custom_target('nested-native-fbc', input : GenericDeclaration, output : 'nested-native.fbc',
    command : [FeatherTests, 'Generics', '@INPUT@', '--emit', '@OUTPUT@'])
  NestedSdkNative = custom_target('nested-native-fnc', input : NestedSdkBytecode, output : 'nested-native.fnc',
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('nested-native-aot', FeatherTests, args : ['Generics', GenericDeclaration, '--aot', NestedSdkNative])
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
if AotEnabled
  ThreadNative = []
  foreach Name : ['threads-root', 'threads-jobs', 'threads-messages']
    ThreadNative += custom_target(Name + '-fnc', depends : NativeDeclarationFiles + [FeatherLlvmModule],
      input : 'fixtures/' + Name + '.fe', output : Name + '.fnc',
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'],
      build_by_default : true)
  endforeach
  if BuildVmAot
    test('threads-aot-runtime', FeatherVmAotCli, args : [ThreadNative[0]],
      depends : ThreadNative + [ThreadsNativeModule, StdioNativeModule])
  endif
endif

CollectionsSource = files('fixtures/collections.fe')
CollectionsBytecode = custom_target('collections-bytecode', input : CollectionsSource, output : 'collections.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
test('collections-source', FeatherCli, args : ['run', CollectionsSource], depends : NativeDeclarationFiles)
test('collections-bytecode', FeatherVmCli, args : [CollectionsBytecode], depends : NativeDeclarationFiles)
CollectionsTests = executable('collections-tests', 'Collections.cpp', '../src/Cli/File.cpp', '../src/Cli/NativeModules.cpp',
  override_options : TestOptions, link_args : TestLinkArgs,
  dependencies : [FeatherCompilerDependency, NativeLoaderSystemDependency])
test('collections-gc-and-types', CollectionsTests, args : [meson.project_build_root() / 'modules'], depends : NativeDeclarationFiles)

MathTimeSource = files('fixtures/math-time.fe')
MathTimeBytecode = custom_target('math-time-bytecode', input : MathTimeSource, output : 'math-time.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
test('math-time-source', FeatherCli, args : ['run', MathTimeSource], depends : NativeDeclarationFiles)
test('math-time-bytecode', FeatherVmCli, args : [MathTimeBytecode], depends : NativeDeclarationFiles)

FastNativeBytecode = custom_target('fast-native-bytecode', input : 'fixtures/fast-native.fe', output : 'fast-native.fbc',
  command : [FeatherCompilerCli, '@INPUT@', '-o', '@OUTPUT@'], depends : NativeDeclarationFiles, build_by_default : true)
test('fast-native-interp', FeatherVmCli, args : ['--jit=off', FastNativeBytecode])
if JitEnabled
  test('fast-native-jit', FeatherVmCli, args : ['--jit=eager', FastNativeBytecode])
endif
if AotEnabled
  FastNativeImage = custom_target('fast-native-image', input : FastNativeBytecode, output : 'fast-native.fnc',
    depends : FeatherLlvmModule,
    command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
  test('fast-native-aot', FeatherVmCli, args : [FastNativeImage])
  if BuildVmAot
    test('fast-native-aot-runtime', FeatherVmAotCli, args : [FastNativeImage], depends : NativeDeclarationFiles)
  endif
endif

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
  override_options : TestOptions, link_args : TestLinkArgs,
  dependencies : NetworkDependencies + [FeatherCompilerDependency])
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

if JitEnabled
  test('jit-workers-eager', FeatherVmCli, args : ['--jit=eager', ThreadArtifacts[0]],
    depends : ThreadArtifacts + [ThreadsNativeModule, StdioNativeModule])
endif

if AotEnabled
  PowerShell = find_program('pwsh', 'powershell', required : false)
  if PowerShell.found()
    AotInvalid = shared_module('aot-wrong-abi', 'AotInvalid.cpp', include_directories : include_directories('../include'))
    SharedAotDeps = StaticConsumer ? [] : [FeatherLibrary, FeatherCodegenLibrary, FeatherCompilerLibrary]
    test('aot-artifacts', PowerShell, args : ['-NoProfile', '-ExecutionPolicy', 'Bypass',
      '-File', files('AotCli.ps1'), FeatherCompilerCli, FeatherCli, FeatherVmCli, AotInvalid, FeatherLlvmModule] + SharedAotDeps,
      depends : [StdioNativeModule, FeatherLlvmModule] + NativeDeclarationFiles, timeout : 90)
    test('aot-build-standalone', PowerShell, args : ['-NoProfile', '-ExecutionPolicy', 'Bypass',
      '-File', files('AotExeCli.ps1'), FeatherCompilerCli, meson.project_build_root(),
      meson.current_source_dir() / 'fixtures', meson.project_build_root() / 'modules',
      StaticConsumer ? '' : FeatherLibrary.full_path()],
      depends : [FeatherRuntimeLibrary, FeatherExeMainLibrary, FeatherLlvmModule, ThreadsNativeModule, StdioNativeModule] + SystemModuleTargets + NativeDeclarationFiles,
      timeout : 120)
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
  depends : [AudioNativeModule, StdioNativeModule, TimeNativeModule])

ViewSource = files('fixtures/stdio-view.fe')
test('stdio-view-interpreter', FeatherCli, args : ['run', '--jit=off', ViewSource], depends : NativeDeclarationFiles)
if JitEnabled
  test('stdio-view-jit', FeatherCli, args : ['run', '--jit=eager', ViewSource], depends : NativeDeclarationFiles)
endif
if AotEnabled
  ViewNative = custom_target('stdio-view-fnc', input : ViewSource, output : 'stdio-view.fnc',
    depends : NativeDeclarationFiles + [FeatherLlvmModule], command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
  test('stdio-view-aot', FeatherVmCli, args : ['--jit=off', ViewNative], depends : StdioNativeModule)
  if BuildVmAot
    test('stdio-view-aot-runtime', FeatherVmAotCli, args : [ViewNative], depends : StdioNativeModule)
  endif
endif
test('cli-removed-ffi-module', FeatherCli, args : ['run', files('fixtures/removed-ffi.fe')], should_fail : true)
if FfiEnabled
  FfiFixture = shared_library('ffi-fixture', 'FfiFixture.cpp',
    include_directories : include_directories('../include'), name_prefix : '', install : false)
  FfiConfig = configuration_data()
  FfiConfig.set('FFI_FIXTURE', './' + import('fs').name(FfiFixture.full_path()))
  FfiGcSource = configure_file(input : 'fixtures/ffi-gc.fe', output : 'ffi-gc.fe', configuration : FfiConfig)
  test('ffi-gc-interpreter', FeatherTests, args : ['FfiGc', FfiGcSource], workdir : meson.current_build_dir(), depends : FfiFixture)
  if JitEnabled
    test('ffi-gc-jit', FeatherTests, args : ['FfiGc', FfiGcSource, 'eager'], workdir : meson.current_build_dir(), depends : FfiFixture)
  endif
  if AotEnabled
    FfiGcNative = custom_target('ffi-gc-fnc', input : FfiGcSource, output : 'ffi-gc.fnc',
      depends : FeatherLlvmModule,
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'], build_by_default : true)
    test('ffi-gc-aot', FeatherTests, args : ['FfiGc', FfiGcNative], workdir : meson.current_build_dir(), depends : FfiFixture)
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
      depends : FeatherLlvmModule,
      command : [FeatherCompilerCli, '--aot', '@INPUT@', '-o', '@OUTPUT@'])
    test('aot-ffi', FeatherVmCli, args : [FfiNative], workdir : meson.current_build_dir(),
      depends : [FfiFixture, TextNativeModule, StdioNativeModule])
    if BuildVmAot
      test('aot-ffi-runtime', FeatherVmAotCli, args : [FfiNative], workdir : meson.current_build_dir(),
        depends : [FfiFixture, TextNativeModule, StdioNativeModule])
    endif
  endif
  test('ffi-bytecode', FeatherVmCli, args : ['--jit=off', FfiBytecode],
    workdir : meson.current_build_dir(), depends : [FfiFixture, TextNativeModule, StdioNativeModule])
endif

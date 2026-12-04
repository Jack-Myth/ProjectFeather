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
LlvmDependency = declare_dependency(include_directories : include_directories('.'),
  compile_args : LlvmCompileArgs, link_args : LlvmArgs)
Config = configuration_data()
LldName = IsWindows ? 'lld-link.exe' : 'ld.lld'
Config.set_quoted('FEATHER_LLD_PATH', run_command(LlvmConfig, '--bindir', check : true).stdout().strip().replace('\\', '/') / LldName)
AotConfig = configure_file(input : 'AotConfig.h.in', output : 'AotConfig.h', configuration : Config)
AotCompilerSources = files('Compiler.cpp', 'LlvmEmitter.cpp', 'Linker.cpp') + [AotConfig]

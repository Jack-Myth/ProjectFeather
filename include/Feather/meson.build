Features = configuration_data()
Features.set10('FEATHER_ENABLE_COMPILER', CompilerEnabled)
Features.set10('FEATHER_ENABLE_CUSTOM_SYNTAX', CustomSyntaxEnabled)
Features.set10('FEATHER_ENABLE_DEBUGGER', get_option('debugger'))
Features.set10('FEATHER_ENABLE_AOT', AotEnabled)
Features.set10('FEATHER_ENABLE_JIT', JitEnabled)
Features.set('FEATHER_ENABLE_FFI', FfiEnabled ? 1 : false)
Features.set10('FEATHER_SHARED', get_option('default_library') != 'static')
configure_file(output : 'Config.h', configuration : Features,
  install_dir : get_option('includedir') / 'Feather')

Headers = ['BinaryArchive.h', 'ByteBuffer.h', 'Export.h', 'FileModulePath.hpp', 'Import.h',
  'NativeClass.h', 'NativeModule.h', 'Program.h', 'Runtime.h', 'Utf8.hpp']
if CompilerEnabled
  Headers += 'Compiler.h'
endif
if get_option('debugger')
  Headers += ['Debug.h', 'Dap.h']
endif
if FfiEnabled
  Headers += 'Ffi.h'
endif
if AotEnabled
  Headers += 'Aot.h'
endif
install_headers('Protocol/Json.h', subdir : 'Feather/Protocol')
install_headers(Headers, subdir : 'Feather')
install_headers('Detail/VmValue.hpp', subdir : 'Feather/Detail')

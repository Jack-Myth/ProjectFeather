BgfxOptions = CMake.subproject_options()
BgfxOptions.add_cmake_defines(PlatformCMakeDefines + {
  'BGFX_BUILD_EXAMPLES': false,
  'BGFX_BUILD_TESTS': false,
  'BGFX_BUILD_TOOLS': false,
  'BGFX_INSTALL': false,
  'BGFX_CUSTOM_TARGETS': false,
  'BGFX_AMALGAMATED': true,
  'BGFX_CONFIG_RENDERER_WEBGPU': false,
})
if meson.get_compiler('cpp').get_id() == 'msvc'
  BgfxOptions.add_cmake_defines({
    'CMAKE_PROJECT_bgfx_INCLUDE': meson.current_source_dir() / 'bgfx-msvc.cmake',
  })
  # bx supplies /EHs-c- itself. Other C++ targets use Meson's exception setting.
  BgfxOptions.set_override_option('cpp_eh', 'none', target : 'bx')
endif
BgfxProject = CMake.subproject('bgfx-cmake',
  required : IsWindows, options : BgfxOptions)

RenderModuleAvailable = BgfxProject.found()
if RenderModuleAvailable
  BgfxDependency = BgfxProject.dependency('bgfx')
  RenderModuleIncludes = include_directories(
    '.',
    '../../subprojects/bgfx-cmake/bgfx/3rdparty',
    '../../subprojects/bgfx-cmake/bimg/3rdparty')
  RenderModuleCppArgs = host_machine.system() == 'windows' ? ['/Zc:preprocessor'] : []
endif

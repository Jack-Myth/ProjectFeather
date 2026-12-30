RuntimeBench = executable('runtime-bench', 'Runtime.cpp',
  link_args : PgoLinkArgs,
  dependencies : [CompilerEnabled ? FeatherCompilerDependency : FeatherDependency], build_by_default : false)
benchmark('runtime', RuntimeBench)

if FfiEnabled
  shared_library('ffi-bench-lib', 'comprehensive/ffi_bench_lib.cpp',
    include_directories : include_directories('../include'),
    name_prefix : '', build_by_default : false)
endif

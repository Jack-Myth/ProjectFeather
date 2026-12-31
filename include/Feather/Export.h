#pragma once
// 定义动态库导出/导入宏（FEATHER_API）与原生扩展模块导出宏（FEATHER_NATIVE_EXPORT）。
#include <Feather/Config.h>

#if defined(_WIN32) && !defined(FEATHER_STATIC) && FEATHER_SHARED
#ifdef FEATHER_BUILD
#define FEATHER_API __declspec(dllexport)
#else
#define FEATHER_API __declspec(dllimport)
#endif
#ifdef FEATHER_COMPILER_BUILD
#define FEATHER_COMPILER_API __declspec(dllexport)
#else
#define FEATHER_COMPILER_API __declspec(dllimport)
#endif
#ifdef FEATHER_DEBUG_BUILD
#define FEATHER_DEBUG_API __declspec(dllexport)
#else
#define FEATHER_DEBUG_API __declspec(dllimport)
#endif
#ifdef FEATHER_CODEGEN_BUILD
#define FEATHER_CODEGEN_API __declspec(dllexport)
#else
#define FEATHER_CODEGEN_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) && !defined(FEATHER_STATIC) && FEATHER_SHARED
#define FEATHER_API __attribute__((visibility("default")))
#define FEATHER_COMPILER_API __attribute__((visibility("default")))
#define FEATHER_DEBUG_API __attribute__((visibility("default")))
#define FEATHER_CODEGEN_API __attribute__((visibility("default")))
#else
#define FEATHER_API
#define FEATHER_COMPILER_API
#define FEATHER_DEBUG_API
#define FEATHER_CODEGEN_API
#endif

#if defined(_WIN32)
#define FEATHER_NATIVE_EXPORT __declspec(dllexport)
#else
#define FEATHER_NATIVE_EXPORT __attribute__((visibility("default")))
#endif

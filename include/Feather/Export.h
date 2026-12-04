#pragma once
#include <Feather/Config.h>

#if defined(_WIN32) && !defined(FEATHER_STATIC) && FEATHER_SHARED
#ifdef FEATHER_BUILD
#define FEATHER_API __declspec(dllexport)
#else
#define FEATHER_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) && !defined(FEATHER_STATIC) && FEATHER_SHARED
#define FEATHER_API __attribute__((visibility("default")))
#else
#define FEATHER_API
#endif

#if defined(_WIN32)
#define FEATHER_NATIVE_EXPORT __declspec(dllexport)
#else
#define FEATHER_NATIVE_EXPORT __attribute__((visibility("default")))
#endif

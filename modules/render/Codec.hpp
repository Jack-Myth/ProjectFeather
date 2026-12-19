// 按需加载外部渲染编解码动态库（如 Draco、WebP 等）的 RAII 封装，用于 glTF 等资产解码。
#pragma once
#include "Assets.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Feather::Render
{
// 仅从 FEATHER_RENDER_CODECS 环境变量指定的绝对路径加载显式配置的编解码库，
// 绝不搜索模型所在目录或当前工作目录以保证安全性。
class Codec
{
#ifdef _WIN32
    HMODULE Library = nullptr;
#endif
public:
    Codec(const char* File, const char* Missing)
    {
#ifdef _WIN32
        wchar_t Folder[32768];
        auto Size = GetEnvironmentVariableW(L"FEATHER_RENDER_CODECS", Folder, 32768);
        if (Size && Size < 32768 && std::filesystem::path(Folder).is_absolute())
        {
            auto Path = std::filesystem::path(Folder) / File;
            Library =
                LoadLibraryExW(Path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (Library)
            return;
#endif
        throw std::invalid_argument(Missing);
    }

    Codec(const Codec&) = delete;

    ~Codec()
    {
#ifdef _WIN32
        FreeLibrary(Library);
#endif
    }

    template <typename Signature> Signature* Function(const char* Name) const
    {
#ifdef _WIN32
        if (auto P = GetProcAddress(Library, Name))
            return reinterpret_cast<Signature*>(P);
#endif
        throw std::invalid_argument(std::string("incompatible render codec, missing ") + Name);
    }
};
} // namespace Feather::Render

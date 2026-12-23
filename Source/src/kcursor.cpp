/**
 * @file kcursor.cpp
 * @brief Native OS cursor registry and switcher implementation.
 */

#include "kcursor.h"
#include "kfilesystem.h"

#include <SDL3/SDL.h>
#include "imgui.h"
#include "stb_image.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__APPLE__)
#  include <TargetConditionals.h>
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#  define NOMINMAX
#  endif
#  include <windows.h>
#  ifdef _MSC_VER
#  pragma comment(lib, "user32.lib")
#  pragma comment(lib, "gdi32.lib")
#  endif
#endif

namespace fs = std::filesystem;

namespace kemena
{
    namespace
    {
        struct CursorEntry
        {
            kString name;
            kString files[5];
        };

        std::vector<CursorEntry> g_entries;
        // Cache key: platform index + "|" + file path -> SDL_Cursor* (stored as void*).
        std::unordered_map<std::string, void *> g_loaded;
        kString g_basePath;
        void *g_activeCursor = nullptr;
        kString g_activeName;
        bool g_customActive = false;

        bool readCursorFileBytes(const kString &path, std::vector<uint8_t> &out)
        {
            out.clear();
            if (path.empty())
                return false;

            std::error_code ec;
            fs::path p(path);
            fs::path resolved = p;
            if (p.is_relative() && !g_basePath.empty())
                resolved = fs::path(g_basePath) / p;

            if (fs::exists(resolved, ec) && fs::is_regular_file(resolved, ec))
            {
                std::ifstream f(resolved, std::ios::binary | std::ios::ate);
                if (f.is_open())
                {
                    const std::streamsize size = f.tellg();
                    if (size > 0)
                    {
                        f.seekg(0, std::ios::beg);
                        out.resize((size_t)size);
                        f.read(reinterpret_cast<char *>(out.data()), size);
                        if (f.good())
                            return true;
                    }
                    out.clear();
                }
            }

            // Packaged / VFS fallback (runtime data root or .pak package).
            std::vector<uint8_t> vfs = kFileSystem::readFile(path);
            if (!vfs.empty())
            {
                out = std::move(vfs);
                return true;
            }
            return false;
        }

#if defined(_WIN32)
        // Decodes the best image inside a Windows .ico file to RGBA8 pixels.
        bool decodeIcoToRgba(const std::vector<uint8_t> &data, std::vector<uint8_t> &rgba, int &outW, int &outH)
        {
            if (data.size() < 6)
                return false;
            auto rd16 = [&](size_t off) -> uint16_t
            {
                return (uint16_t)(data[off] | ((uint16_t)data[off + 1] << 8));
            };
            auto rd32 = [&](size_t off) -> uint32_t
            {
                return (uint32_t)data[off] | ((uint32_t)data[off + 1] << 8) |
                       ((uint32_t)data[off + 2] << 16) | ((uint32_t)data[off + 3] << 24);
            };

            if (rd16(0) != 0 || rd16(2) != 1) // reserved == 0, type == 1 (icon)
                return false;
            const int count = (int)rd16(4);
            if (count <= 0)
                return false;

            int bestW = 0, bestH = 0, bestBpp = 0;
            uint32_t bestBytes = 0, bestOff = 0;
            int bestScore = -1;
            for (int i = 0; i < count; ++i)
            {
                const size_t e = 6 + (size_t)i * 16;
                if (e + 16 > data.size())
                    break;
                const int w = data[e] == 0 ? 256 : (int)data[e];
                const int h = data[e + 1] == 0 ? 256 : (int)data[e + 1];
                const int bpp = (int)rd16(e + 6);
                const uint32_t bytes = rd32(e + 8);
                const uint32_t off = rd32(e + 12);
                if (bytes == 0 || (size_t)off + (size_t)bytes > data.size())
                    continue;
                int score = w * h;
                if (bpp >= 32) score += 1000000;
                else if (bpp >= 24) score += 500000;
                if (score > bestScore)
                {
                    bestScore = score;
                    bestW = w; bestH = h; bestBpp = bpp;
                    bestBytes = bytes; bestOff = off;
                }
            }
            if (bestScore < 0 || bestW <= 0 || bestH <= 0 || bestW > 256 || bestH > 256)
                return false;

            HICON hIcon = CreateIconFromResourceEx((PBYTE)(data.data() + bestOff), bestBytes,
                                                   TRUE, 0x00030000, bestW, bestH, LR_DEFAULTCOLOR);
            if (!hIcon)
                return false;

            BITMAPINFO bmi;
            memset(&bmi, 0, sizeof(bmi));
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = bestW;
            bmi.bmiHeader.biHeight = -bestH; // top-down
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            void *bits = nullptr;
            HDC hdc = GetDC(nullptr);
            HBITMAP hbm = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            HDC memdc = CreateCompatibleDC(hdc);
            HGDIOBJ old = SelectObject(memdc, hbm);
            if (bits)
                memset(bits, 0, (size_t)bestW * bestH * 4);
            const BOOL drew = DrawIconEx(memdc, 0, 0, hIcon, bestW, bestH, 0, nullptr, DI_NORMAL);
            GdiFlush();

            bool ok = false;
            if (drew && bits)
            {
                rgba.resize((size_t)bestW * bestH * 4);
                const uint8_t *src = (const uint8_t *)bits;
                bool anyAlpha = false;
                for (int i = 0; i < bestW * bestH; ++i)
                {
                    rgba[i * 4 + 0] = src[i * 4 + 2];
                    rgba[i * 4 + 1] = src[i * 4 + 1];
                    rgba[i * 4 + 2] = src[i * 4 + 0];
                    rgba[i * 4 + 3] = src[i * 4 + 3];
                    if (rgba[i * 4 + 3] != 0)
                        anyAlpha = true;
                }
                if (!anyAlpha)
                {
                    // Legacy icon without an alpha channel: black acts as the transparent key.
                    for (int i = 0; i < bestW * bestH; ++i)
                    {
                        const bool transparent = rgba[i * 4 + 0] == 0 &&
                                                 rgba[i * 4 + 1] == 0 &&
                                                 rgba[i * 4 + 2] == 0;
                        rgba[i * 4 + 3] = transparent ? 0 : 255;
                    }
                }
                outW = bestW;
                outH = bestH;
                ok = true;
            }

            SelectObject(memdc, old);
            DeleteObject(hbm);
            DeleteDC(memdc);
            ReleaseDC(nullptr, hdc);
            DestroyIcon(hIcon);
            return ok;
        }
#endif

        void *loadNativeCursor(const kString &path)
        {
            std::vector<uint8_t> bytes;
            if (!readCursorFileBytes(path, bytes) || bytes.empty())
                return nullptr;

            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            bool decoded = false;

#if defined(_WIN32)
            if (bytes.size() >= 4 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 1 && bytes[3] == 0)
                decoded = decodeIcoToRgba(bytes, rgba, w, h);
#endif

            if (!decoded)
            {
                int comp = 0;
                unsigned char *pixels = stbi_load_from_memory(bytes.data(), (int)bytes.size(),
                                                              &w, &h, &comp, 4);
                if (!pixels || w <= 0 || h <= 0 || w > 256 || h > 256)
                {
                    if (pixels)
                        stbi_image_free(pixels);
                    return nullptr;
                }
                rgba.assign(pixels, pixels + (size_t)w * h * 4);
                stbi_image_free(pixels);
                decoded = true;
            }

            if (!decoded || w <= 0 || h <= 0)
                return nullptr;

            SDL_Surface *surface = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32,
                                                         rgba.data(), w * 4);
            if (!surface)
                return nullptr;
            SDL_Cursor *cursor = SDL_CreateColorCursor(surface, 0, 0);
            SDL_DestroySurface(surface);
            return (void *)cursor;
        }
    }

    int kCursor::platformIndex()
    {
#if defined(__ANDROID__)
        return PLATFORM_ANDROID;
#elif defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
        return PLATFORM_IOS;
#elif defined(__APPLE__)
        return PLATFORM_MAC;
#elif defined(_WIN32)
        return PLATFORM_WINDOWS;
#else
        return PLATFORM_LINUX;
#endif
    }

    const char *kCursor::platformKey()
    {
        static const char *keys[PLATFORM_COUNT] = { "windows", "mac", "linux", "android", "ios" };
        return keys[platformIndex()];
    }

    void kCursor::clear()
    {
        reset();
        for (auto &kv : g_loaded)
            if (kv.second)
                SDL_DestroyCursor((SDL_Cursor *)kv.second);
        g_loaded.clear();
        g_entries.clear();
    }

    void kCursor::setBasePath(const kString &basePath)
    {
        g_basePath = basePath;
    }

    void kCursor::define(const kString &name,
                         const kString &windowsFile,
                         const kString &macFile,
                         const kString &linuxFile,
                         const kString &androidFile,
                         const kString &iosFile)
    {
        if (name.empty())
            return;
        CursorEntry entry;
        entry.name = name;
        entry.files[PLATFORM_WINDOWS] = windowsFile;
        entry.files[PLATFORM_MAC] = macFile;
        entry.files[PLATFORM_LINUX] = linuxFile;
        entry.files[PLATFORM_ANDROID] = androidFile;
        entry.files[PLATFORM_IOS] = iosFile;
        for (auto &existing : g_entries)
        {
            if (existing.name == name)
            {
                existing = entry;
                return;
            }
        }
        g_entries.push_back(entry);
    }

    bool kCursor::set(const kString &name)
    {
        if (name.empty())
        {
            reset();
            return false;
        }

        const CursorEntry *entry = nullptr;
        for (const auto &e : g_entries)
            if (e.name == name)
            {
                entry = &e;
                break;
            }
        if (!entry)
            return false;

        const int pi = platformIndex();
        const kString &file = entry->files[pi];
        if (file.empty())
            return false;

        const std::string cacheKey = std::to_string(pi) + "|" + file;
        void *cursor = nullptr;
        auto it = g_loaded.find(cacheKey);
        if (it != g_loaded.end())
        {
            cursor = it->second;
        }
        else
        {
            cursor = loadNativeCursor(file);
            if (!cursor)
                return false;
            g_loaded[cacheKey] = cursor;
        }

        if (!SDL_SetCursor((SDL_Cursor *)cursor))
            return false;

        g_activeCursor = cursor;
        g_activeName = name;
        g_customActive = true;

        // The editor's ImGui SDL backend re-applies its own cursor every frame.
        // Disable that while a native game cursor is active so the OS cursor set
        // above stays in effect; harmless when no ImGui context exists (runtime).
        if (ImGui::GetCurrentContext() != nullptr)
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        return true;
    }

    void kCursor::reset()
    {
        if (g_customActive || g_activeCursor)
        {
            if (SDL_Cursor *def = SDL_GetDefaultCursor())
                SDL_SetCursor(def);
            SDL_ShowCursor();
        }
        g_activeCursor = nullptr;
        g_activeName.clear();
        g_customActive = false;

        if (ImGui::GetCurrentContext() != nullptr)
            ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    }

    bool kCursor::has(const kString &name)
    {
        for (const auto &e : g_entries)
            if (e.name == name)
                return true;
        return false;
    }

    bool kCursor::isCustomActive()
    {
        return g_customActive;
    }

    kString kCursor::getActiveName()
    {
        return g_activeName;
    }

    void kCursor::shutdown()
    {
        reset();
        for (auto &kv : g_loaded)
            if (kv.second)
                SDL_DestroyCursor((SDL_Cursor *)kv.second);
        g_loaded.clear();
        g_entries.clear();
        g_basePath.clear();
    }
}

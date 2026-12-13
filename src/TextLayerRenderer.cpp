#include "TextLayerRenderer.hpp"

#include "Fs/VFS.h"
#include "Utils/Logging.h"

#include <nlohmann/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>
#include <unordered_map>

namespace lcdfusion_wpe
{

namespace
{

std::string ToLowerStr(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::wstring Utf8ToWideText(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

const nlohmann::json* UnwrapValue(const nlohmann::json& obj, const char* key) {
    if (! obj.is_object() || ! obj.contains(key)) return nullptr;
    const auto& v = obj.at(key);
    if (v.is_null()) return nullptr;
    if (v.is_object() && v.contains("value")) return &v.at("value");
    return &v;
}

std::string ReadStringField(const nlohmann::json& obj, const char* key, const std::string& def) {
    const auto* v = UnwrapValue(obj, key);
    if (! v || v->is_null()) return def;
    if (v->is_string()) return v->get<std::string>();
    return def;
}

float ReadFloatField(const nlohmann::json& obj, const char* key, float def) {
    const auto* v = UnwrapValue(obj, key);
    if (! v || v->is_null()) return def;
    if (v->is_number()) return static_cast<float>(v->get<double>());
    if (v->is_string()) {
        try { return std::stof(v->get<std::string>()); } catch (...) { return def; }
    }
    return def;
}

bool ReadBoolField(const nlohmann::json& obj, const char* key, bool def) {
    const auto* v = UnwrapValue(obj, key);
    if (! v || v->is_null()) return def;
    if (v->is_boolean()) return v->get<bool>();
    if (v->is_number()) return v->get<double>() != 0.0;
    if (v->is_string()) {
        std::string s = ToLowerStr(v->get<std::string>());
        if (s == "true" || s == "1") return true;
        if (s == "false" || s == "0") return false;
    }
    return def;
}

template<std::size_t N>
std::array<float, N> ReadVecField(const nlohmann::json& obj, const char* key,
                                  std::array<float, N> def) {
    const auto* v = UnwrapValue(obj, key);
    if (! v || v->is_null()) return def;
    if (v->is_number()) {
        float f = static_cast<float>(v->get<double>());
        def.fill(f);
        return def;
    }
    if (v->is_string()) {
        std::istringstream iss(v->get<std::string>());
        for (std::size_t i = 0; i < N; ++i) {
            float val = def[i];
            if (! (iss >> val)) break;
            def[i] = val;
        }
    }
    return def;
}

std::wstring SystemFontFallback(const std::string& fontSpec) {
    std::string lo = ToLowerStr(fontSpec);
    if (lo.find("mono") != std::string::npos || lo.find("consol") != std::string::npos)
        return L"Consolas";
    if (lo.find("serif") != std::string::npos && lo.find("sans") == std::string::npos)
        return L"Georgia";
    return L"Segoe UI";
}

uint64_t HashBytes(uint64_t h, const void* data, std::size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

template <typename T>
uint64_t HashVal(uint64_t h, const T& v) {
    return HashBytes(h, &v, sizeof(T));
}

uint64_t HashStr(uint64_t h, const std::string& s) {
    h = HashVal(h, s.size());
    return HashBytes(h, s.data(), s.size());
}

} // namespace

struct TextLayerRenderer::Impl {
    ULONG_PTR                                                 gdiplusToken { 0 };
    bool                                                      gdiplusOk { false };
    std::unique_ptr<Gdiplus::PrivateFontCollection>           fontCollection;
    std::unordered_map<std::string, std::wstring>             fontFamilyMap;
    std::vector<std::vector<uint8_t>>                         fontBuffers;
    std::unordered_map<std::string, std::unique_ptr<Gdiplus::Font>> fontCache;

    // Cached premultiplied BGRA overlay + tight non-transparent bounding box
    uint64_t             cachedHash { 0 };
    bool                 cacheValid { false };
    uint32_t             cachedW { 0 };
    uint32_t             cachedH { 0 };
    std::vector<uint8_t> overlayPbgra;
    bool                 hasNonZeroPixels { false };
    uint32_t             dirtyMinX { 0 };
    uint32_t             dirtyMinY { 0 };
    uint32_t             dirtyMaxX { 0 };
    uint32_t             dirtyMaxY { 0 };

    Impl() = default;

    ~Impl() {
        fontCache.clear();
        fontCollection.reset();
        fontBuffers.clear();
        if (gdiplusOk) {
            Gdiplus::GdiplusShutdown(gdiplusToken);
            gdiplusOk = false;
        }
    }

    bool EnsureGdiplusStarted() {
        if (gdiplusOk) return true;
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&gdiplusToken, &input, nullptr) == Gdiplus::Ok) {
            gdiplusOk = true;
            if (! fontCollection) {
                fontCollection = std::make_unique<Gdiplus::PrivateFontCollection>();
            }
        }
        return gdiplusOk;
    }

    void InvalidateOverlayCache() {
        cacheValid       = false;
        cachedHash       = 0;
        hasNonZeroPixels = false;
    }

    void ResetFonts() {
        fontCache.clear();
        fontFamilyMap.clear();
        fontCollection.reset();
        fontBuffers.clear();
        InvalidateOverlayCache();
        overlayPbgra.clear();
        cachedW = 0;
        cachedH = 0;
        if (gdiplusOk) {
            fontCollection = std::make_unique<Gdiplus::PrivateFontCollection>();
        }
    }

    void EnsureFontLoaded(const std::string& fontPath, wallpaper::fs::VFS& vfs) {
        if (! EnsureGdiplusStarted() || fontPath.empty()) return;
        if (fontFamilyMap.count(fontPath) > 0) return;

        std::string lo = ToLowerStr(fontPath);
        if (lo.rfind("systemfont_", 0) == 0) {
            fontFamilyMap[fontPath] = SystemFontFallback(fontPath);
            return;
        }

        std::string vfsPath = "/assets/" + fontPath;
        if (! vfs.Contains(vfsPath)) {
            fontFamilyMap[fontPath] = SystemFontFallback(fontPath);
            return;
        }

        auto stream = vfs.Open(vfsPath);
        if (! stream) {
            fontFamilyMap[fontPath] = SystemFontFallback(fontPath);
            return;
        }

        std::string bytes = stream->ReadAllStr();
        if (bytes.empty()) {
            fontFamilyMap[fontPath] = SystemFontFallback(fontPath);
            return;
        }

        // Load into PrivateFontCollection and identify the newly registered family name.
        if (fontCollection) {
            int beforeCount = fontCollection->GetFamilyCount();
            std::vector<Gdiplus::FontFamily> beforeFams(static_cast<std::size_t>(std::max(0, beforeCount)));
            int beforeGot = 0;
            if (beforeCount > 0) {
                fontCollection->GetFamilies(beforeCount, beforeFams.data(), &beforeGot);
            }

            std::vector<uint8_t> buf(bytes.begin(), bytes.end());
            auto st = fontCollection->AddMemoryFont(buf.data(), static_cast<INT>(buf.size()));
            if (st == Gdiplus::Ok) {
                fontBuffers.push_back(std::move(buf));
                int afterCount = fontCollection->GetFamilyCount();
                if (afterCount > 0) {
                    std::vector<Gdiplus::FontFamily> afterFams(static_cast<std::size_t>(afterCount));
                    int afterGot = 0;
                    fontCollection->GetFamilies(afterCount, afterFams.data(), &afterGot);
                    // Pick a newly added family name, or the last one if duplicate family.
                    std::wstring chosen;
                    for (int i = afterGot - 1; i >= 0; --i) {
                        WCHAR name[LF_FACESIZE] = {};
                        if (afterFams[static_cast<std::size_t>(i)].GetFamilyName(name) == Gdiplus::Ok && name[0] != 0) {
                            bool existed = false;
                            for (int j = 0; j < beforeGot; ++j) {
                                WCHAR bname[LF_FACESIZE] = {};
                                if (beforeFams[static_cast<std::size_t>(j)].GetFamilyName(bname) == Gdiplus::Ok &&
                                    wcscmp(name, bname) == 0) {
                                    existed = true;
                                    break;
                                }
                            }
                            if (! existed) {
                                chosen = name;
                                break;
                            }
                            if (chosen.empty()) chosen = name;
                        }
                    }
                    if (! chosen.empty()) {
                        fontFamilyMap[fontPath] = chosen;
                        return;
                    }
                }
            }
        }

        fontFamilyMap[fontPath] = SystemFontFallback(fontPath);
    }

    Gdiplus::Font* GetOrCreateFontForLayer(const TextLayerState& layer, float pxSize) {
        const long        quantHalfPx = std::max<long>(2, std::lround(pxSize * 2.0f));
        const float       quantPx     = static_cast<float>(quantHalfPx) * 0.5f;
        const std::string cacheKey    = layer.font + "#" + std::to_string(quantHalfPx);

        auto cit = fontCache.find(cacheKey);
        if (cit != fontCache.end()) {
            return cit->second.get();
        }

        std::wstring famName = SystemFontFallback(layer.font);
        auto         it      = fontFamilyMap.find(layer.font);
        if (it != fontFamilyMap.end() && ! it->second.empty()) {
            famName = it->second;
        }

        std::unique_ptr<Gdiplus::Font> created;

        // Try private font collection first for embedded TTF/OTF fonts.
        if (fontCollection) {
            Gdiplus::FontFamily fam(famName.c_str(), fontCollection.get());
            if (fam.GetLastStatus() == Gdiplus::Ok) {
                INT style = Gdiplus::FontStyleRegular;
                if (! fam.IsStyleAvailable(style)) {
                    if (fam.IsStyleAvailable(Gdiplus::FontStyleBold))
                        style = Gdiplus::FontStyleBold;
                    else if (fam.IsStyleAvailable(Gdiplus::FontStyleItalic))
                        style = Gdiplus::FontStyleItalic;
                }
                auto f = std::make_unique<Gdiplus::Font>(&fam, quantPx, style, Gdiplus::UnitPixel);
                if (f->GetLastStatus() == Gdiplus::Ok) created = std::move(f);
            }
        }

        // Fallback to installed system font
        if (! created) {
            Gdiplus::FontFamily sysFam(famName.c_str());
            if (sysFam.GetLastStatus() == Gdiplus::Ok) {
                auto f = std::make_unique<Gdiplus::Font>(
                    &sysFam, quantPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                if (f->GetLastStatus() == Gdiplus::Ok) created = std::move(f);
            }
        }

        if (! created) {
            Gdiplus::FontFamily defFam(L"Segoe UI");
            created = std::make_unique<Gdiplus::Font>(
                &defFam, quantPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        }

        if (fontCache.size() > 128) {
            fontCache.clear();
        }
        Gdiplus::Font* raw = created.get();
        fontCache.emplace(cacheKey, std::move(created));
        return raw;
    }
};

TextLayerRenderer::TextLayerRenderer(): m_impl(std::make_unique<Impl>()) {}
TextLayerRenderer::~TextLayerRenderer() = default;

void TextLayerRenderer::Clear() {
    m_layers.clear();
    if (m_impl) m_impl->ResetFonts();
}

bool TextLayerRenderer::LoadFromSceneJson(const std::string& effectiveSceneJson,
                                          wallpaper::fs::VFS& vfs) {
    Clear();
    if (effectiveSceneJson.empty()) return true;

    try {
        auto j = nlohmann::json::parse(effectiveSceneJson);
        if (! j.is_object() || ! j.contains("objects") || ! j["objects"].is_array())
            return true;

        for (const auto& obj : j["objects"]) {
            if (! obj.is_object() || ! obj.contains("text") || obj["text"].is_null())
                continue;

            TextLayerState layer {};
            layer.id              = obj.contains("id") && obj["id"].is_number_integer() ? obj["id"].get<int>() : 0;
            layer.name            = ReadStringField(obj, "name", "");
            layer.text            = ReadStringField(obj, "text", "");
            layer.font            = ReadStringField(obj, "font", "systemfont_sansserif");
            layer.horizontalAlign = ToLowerStr(ReadStringField(obj, "horizontalalign", "center"));
            layer.verticalAlign   = ToLowerStr(ReadStringField(obj, "verticalalign", "center"));
            layer.origin          = ReadVecField<3>(obj, "origin", { 0.0f, 0.0f, 0.0f });
            layer.scale           = ReadVecField<3>(obj, "scale", { 1.0f, 1.0f, 1.0f });
            layer.angles          = ReadVecField<3>(obj, "angles", { 0.0f, 0.0f, 0.0f });
            layer.size            = ReadVecField<2>(obj, "size", { 256.0f, 64.0f });
            layer.color           = ReadVecField<3>(obj, "color", { 1.0f, 1.0f, 1.0f });
            layer.backgroundColor = ReadVecField<3>(obj, "backgroundcolor", { 0.0f, 0.0f, 0.0f });
            layer.pointSize       = ReadFloatField(obj, "pointsize", 24.0f);
            layer.alpha           = ReadFloatField(obj, "alpha", 1.0f);
            layer.padding         = ReadFloatField(obj, "padding", 0.0f);
            layer.visible         = ReadBoolField(obj, "visible", true);
            layer.opaqueBackground = ReadBoolField(obj, "opaquebackground", false);

            if (m_impl) m_impl->EnsureFontLoaded(layer.font, vfs);
            m_layers.push_back(std::move(layer));
        }
        return true;
    } catch (const std::exception& ex) {
        LOG_ERROR("TextLayerRenderer::LoadFromSceneJson warning: %s", ex.what());
        return false;
    }
}

bool TextLayerRenderer::HasVisibleLayers() const {
    for (const auto& l : m_layers) {
        if (l.visible && l.alpha > 0.005f && ! l.text.empty()) return true;
    }
    return false;
}

TextLayerState* TextLayerRenderer::FindById(int id) {
    if (id == 0) return nullptr;
    for (auto& l : m_layers) {
        if (l.id == id) return &l;
    }
    return nullptr;
}

TextLayerState* TextLayerRenderer::FindByName(const std::string& name) {
    if (name.empty()) return nullptr;
    for (auto& l : m_layers) {
        if (l.name == name) return &l;
    }
    return nullptr;
}

void TextLayerRenderer::CompositeOntoBgra(uint8_t* bgra, uint32_t outW, uint32_t outH,
                                          uint32_t stride, double orthoW, double orthoH,
                                          double camW, double camH, double renderScale) {
    if (! m_impl || ! bgra || outW == 0 || outH == 0) return;
    if (! HasVisibleLayers()) return;
    if (camW <= 1.0 || camH <= 1.0) return;
    if (! m_impl->EnsureGdiplusStarted()) return;

    // Compute state hash over all visible text layers and viewport parameters.
    uint64_t stateHash = 14695981039346656037ULL;
    stateHash          = HashVal(stateHash, outW);
    stateHash          = HashVal(stateHash, outH);
    stateHash          = HashVal(stateHash, orthoW);
    stateHash          = HashVal(stateHash, orthoH);
    stateHash          = HashVal(stateHash, camW);
    stateHash          = HashVal(stateHash, camH);
    stateHash          = HashVal(stateHash, renderScale);
    for (const auto& layer : m_layers) {
        if (! layer.visible || layer.alpha <= 0.005f || layer.text.empty()) continue;
        stateHash = HashVal(stateHash, layer.id);
        stateHash = HashStr(stateHash, layer.text);
        stateHash = HashStr(stateHash, layer.font);
        stateHash = HashStr(stateHash, layer.horizontalAlign);
        stateHash = HashStr(stateHash, layer.verticalAlign);
        stateHash = HashVal(stateHash, layer.origin);
        stateHash = HashVal(stateHash, layer.scale);
        stateHash = HashVal(stateHash, layer.angles);
        stateHash = HashVal(stateHash, layer.size);
        stateHash = HashVal(stateHash, layer.color);
        stateHash = HashVal(stateHash, layer.backgroundColor);
        stateHash = HashVal(stateHash, layer.pointSize);
        stateHash = HashVal(stateHash, layer.alpha);
        stateHash = HashVal(stateHash, layer.padding);
        stateHash = HashVal(stateHash, layer.opaqueBackground);
    }

    if (! m_impl->cacheValid || m_impl->cachedHash != stateHash ||
        m_impl->cachedW != outW || m_impl->cachedH != outH) {
        const std::size_t overlayStride = static_cast<std::size_t>(outW) * 4u;
        m_impl->overlayPbgra.assign(overlayStride * outH, 0u);
        m_impl->cachedW = outW;
        m_impl->cachedH = outH;

        const float rs        = static_cast<float>(std::clamp(renderScale, 0.25, 1.0));
        const float minBoxW   = std::max(6.0f, 24.0f * rs);
        const float minBoxH   = std::max(5.0f, 18.0f * rs);
        const float minFontPx = std::max(3.0f, 9.0f * rs);

        Gdiplus::Bitmap bmp(static_cast<INT>(outW),
                            static_cast<INT>(outH),
                            static_cast<INT>(overlayStride),
                            PixelFormat32bppPARGB,
                            m_impl->overlayPbgra.data());
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

        const double safeOrthoW    = (orthoW > 1.0) ? orthoW : camW;
        const double safeOrthoH    = (orthoH > 1.0) ? orthoH : camH;
        const double scaleXOut     = static_cast<double>(outW) / safeOrthoW;
        const double scaleYOut     = static_cast<double>(outH) / safeOrthoH;
        const double textUnitScale = std::sqrt(scaleXOut * scaleYOut);

        for (const auto& layer : m_layers) {
            if (! layer.visible || layer.alpha <= 0.005f || layer.text.empty()) continue;

            const double sx = (static_cast<double>(layer.origin[0]) / safeOrthoW) * static_cast<double>(outW);
            const double sy = (1.0 - static_cast<double>(layer.origin[1]) / safeOrthoH) * static_cast<double>(outH);

            const float scaleX = std::max(0.01f, std::abs(layer.scale[0]));
            const float scaleY = std::max(0.01f, std::abs(layer.scale[1]));
            const float boxW   = std::max(minBoxW, static_cast<float>(layer.size[0] * textUnitScale * scaleX));
            const float boxH   = std::max(minBoxH, static_cast<float>(layer.size[1] * textUnitScale * scaleY));

            float fontPx = static_cast<float>(std::max(1.0f, layer.pointSize) * 2.6667 * textUnitScale * scaleY);
            fontPx       = std::clamp(fontPx, minFontPx, static_cast<float>(outH));

            Gdiplus::Font* font = m_impl->GetOrCreateFontForLayer(layer, fontPx);
            if (! font) continue;

            auto toByte = [](float c) -> BYTE {
                return static_cast<BYTE>(std::clamp(std::lround(c * 255.0f), 0L, 255L));
            };
            BYTE a  = toByte(layer.alpha);
            BYTE r  = toByte(layer.color[0]);
            BYTE gr = toByte(layer.color[1]);
            BYTE b  = toByte(layer.color[2]);

            Gdiplus::GraphicsState st = g.Save();
            g.TranslateTransform(static_cast<Gdiplus::REAL>(sx), static_cast<Gdiplus::REAL>(sy));
            if (std::abs(layer.angles[2]) > 1e-4f) {
                float deg = -layer.angles[2] * 57.2957795f;
                g.RotateTransform(deg);
            }

            Gdiplus::StringFormat fmt;
            const float           padX  = std::max(0.0f, layer.padding) * static_cast<float>(textUnitScale * scaleX);
            const float           padY  = std::max(0.0f, layer.padding) * static_cast<float>(textUnitScale * scaleY);
            float                 rectX = -boxW * 0.5f;
            float                 rectY = -boxH * 0.5f;
            float                 drawX = 0.0f;
            float                 drawY = 0.0f;

            if (layer.horizontalAlign == "left") {
                fmt.SetAlignment(Gdiplus::StringAlignmentNear);
                rectX = 0.0f;
                drawX = padX;
            } else if (layer.horizontalAlign == "right") {
                fmt.SetAlignment(Gdiplus::StringAlignmentFar);
                rectX = -boxW;
                drawX = -padX;
            } else {
                fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
                rectX = -boxW * 0.5f;
            }

            if (layer.verticalAlign == "top") {
                fmt.SetLineAlignment(Gdiplus::StringAlignmentNear);
                rectY = 0.0f;
                drawY = padY;
            } else if (layer.verticalAlign == "bottom") {
                fmt.SetLineAlignment(Gdiplus::StringAlignmentFar);
                rectY = -boxH;
                drawY = -padY;
            } else {
                fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                rectY = -boxH * 0.5f;
            }

            if (layer.opaqueBackground) {
                Gdiplus::RectF      bgRect(rectX - padX, rectY - padY, boxW + padX * 2.0f, boxH + padY * 2.0f);
                Gdiplus::SolidBrush bgBrush(Gdiplus::Color(
                    a, toByte(layer.backgroundColor[0]), toByte(layer.backgroundColor[1]), toByte(layer.backgroundColor[2])));
                g.FillRectangle(&bgBrush, bgRect);
            }

            fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoClip | Gdiplus::StringFormatFlagsNoWrap);

            std::wstring        wtext = Utf8ToWideText(layer.text);
            Gdiplus::SolidBrush textBrush(Gdiplus::Color(a, r, gr, b));
            g.DrawString(wtext.c_str(), -1, font, Gdiplus::PointF(drawX, drawY), &fmt, &textBrush);

            g.Restore(st);
        }

        // Compute tight bounding box of non-transparent pixels in the cached overlay.
        uint32_t minX = outW, minY = outH, maxX = 0, maxY = 0;
        bool     anyPx = false;
        for (uint32_t y = 0; y < outH; ++y) {
            const auto* row32 = reinterpret_cast<const uint32_t*>(
                m_impl->overlayPbgra.data() + static_cast<std::size_t>(y) * overlayStride);
            for (uint32_t x = 0; x < outW; ++x) {
                if ((row32[x] & 0xFF000000u) != 0) {
                    if (! anyPx) {
                        minX = maxX = x;
                        minY = maxY = y;
                        anyPx       = true;
                    } else {
                        if (x < minX) minX = x;
                        if (x > maxX) maxX = x;
                        if (y < minY) minY = y;
                        if (y > maxY) maxY = y;
                    }
                }
            }
        }
        m_impl->hasNonZeroPixels = anyPx;
        m_impl->dirtyMinX        = minX;
        m_impl->dirtyMinY        = minY;
        m_impl->dirtyMaxX        = maxX;
        m_impl->dirtyMaxY        = maxY;
        m_impl->cachedHash       = stateHash;
        m_impl->cacheValid       = true;
    }

    if (! m_impl->hasNonZeroPixels) return;

    // Fast premultiplied alpha-blend over only the tight non-transparent bounding box.
    const std::size_t overlayStride = static_cast<std::size_t>(outW) * 4u;
    for (uint32_t y = m_impl->dirtyMinY; y <= m_impl->dirtyMaxY; ++y) {
        const uint8_t* srcRow = m_impl->overlayPbgra.data() + static_cast<std::size_t>(y) * overlayStride;
        uint8_t*       dstRow = bgra + static_cast<std::size_t>(y) * stride;
        for (uint32_t x = m_impl->dirtyMinX; x <= m_impl->dirtyMaxX; ++x) {
            const uint8_t* s = srcRow + static_cast<std::size_t>(x) * 4u;
            const uint32_t a = s[3];
            if (a == 0) continue;
            uint8_t* d = dstRow + static_cast<std::size_t>(x) * 4u;
            if (a == 255) {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                d[3] = 255;
            } else {
                const uint32_t invA = 255u - a;
                d[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[0] + ((d[0] * invA + 127u) / 255u)));
                d[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[1] + ((d[1] * invA + 127u) / 255u)));
                d[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[2] + ((d[2] * invA + 127u) / 255u)));
                d[3] = 255;
            }
        }
    }
}

} // namespace lcdfusion_wpe

#include "RendererEngine.hpp"
#include "AudioSpectrumWin32.hpp"
#include "DiagLog.hpp"
#include "SceneScriptEngine.hpp"
#include "ShmWriter.hpp"
#include "TextLayerRenderer.hpp"
#include "VideoPlayerWin32.hpp"
#include "WebWallpaperWin32.hpp"
#include "win_compat.h"

#include "Audio/SoundManager.h"
#include "Fs/CBinaryStream.h"
#include "Fs/PhysicalFs.h"
#include "Fs/VFS.h"
#include "Interface/IShaderValueUpdater.h"
#include "Particle/ParticleSystem.h"
#include "RenderGraph/RenderGraph.hpp"
#include "Scene/Scene.h"
#include "Scene/SceneCamera.h"
#include "SceneWallpaperSurface.hpp"
#include "Utils/Logging.h"
#include "VulkanRender/SceneToRenderGraph.hpp"
#include "VulkanRender/VulkanRender.hpp"
#include "WPPkgFs.hpp"
#include "WPSceneParser.hpp"
#include "WPShaderValueUpdater.hpp"
#include "WPTexImageParser.hpp"

#include <windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace lcdfusion_wpe
{

namespace
{

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

int ParseFitModeInt(const std::string& mode) {
    std::string m = ToLowerAscii(mode);
    if (m == "fit" || m == "aspectfit") return 1;
    if (m == "stretch") return 2;
    return 0; // fill / aspectcrop
}

wallpaper::FillMode ToWallpaperFillMode(int fitMode) {
    if (fitMode == 1) return wallpaper::FillMode::ASPECTFIT;
    if (fitMode == 2) return wallpaper::FillMode::STRETCH;
    return wallpaper::FillMode::ASPECTCROP;
}

void CleanupStaleTempVideoTexFiles(const std::wstring& tempRoot, DWORD currentPid) {
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, L"Local\\LcdFusion_WpeTexVidCleanup");
    if (hMutex) {
        DWORD wait = WaitForSingleObject(hMutex, 0);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            CloseHandle(hMutex);
            return;
        }
    }

    std::wstring base = tempRoot;
    if (! base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    std::wstring       pattern = base + L"LcdFusion_WpeTexVid_*";
    const std::wstring prefix  = L"LcdFusion_WpeTexVid_";
    WIN32_FIND_DATAW   fd {};
    HANDLE             hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
            std::wstring name = fd.cFileName;
            if (name.rfind(prefix, 0) != 0) continue;
            auto rest = name.substr(prefix.size());
            auto sep  = rest.find(L'_');
            if (sep == std::wstring::npos) continue;
            DWORD pid = 0;
            try {
                pid = static_cast<DWORD>(std::stoul(rest.substr(0, sep)));
            } catch (...) {
                continue;
            }
            if (pid == 0 || pid == currentPid) continue;
            bool   alive   = false;
            HANDLE hProc   = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            DWORD  openErr = hProc ? 0 : GetLastError();
            if (hProc) {
                DWORD code = 0;
                if (GetExitCodeProcess(hProc, &code) && code == STILL_ACTIVE) alive = true;
                CloseHandle(hProc);
            } else if (openErr == ERROR_ACCESS_DENIED) {
                alive = true;
            }
            if (! alive) {
                std::wstring fullPath = base + name;
                DIAG_INFO("Cleanup", "Removing stale video-tex temp file for pid=%lu (openErr=%lu)",
                          static_cast<unsigned long>(pid), static_cast<unsigned long>(openErr));
                DeleteFileW(fullPath.c_str());
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    if (hMutex) {
        ReleaseMutex(hMutex);
        CloseHandle(hMutex);
    }
}

std::string ReadFileUtf8(const std::filesystem::path& path) {
    auto u8 = path.u8string();
    std::string utf8(reinterpret_cast<const char*>(u8.data()), u8.size());
    auto stream = wallpaper::fs::CreateCBinaryStream(utf8);
    if (! stream) return {};
    return stream->ReadAllStr();
}

std::string JsonScalarToString(const nlohmann::json& j) {
    if (j.is_string()) return j.get<std::string>();
    if (j.is_boolean()) return j.get<bool>() ? "true" : "false";
    if (j.is_number_integer()) return std::to_string(j.get<int64_t>());
    if (j.is_number_unsigned()) return std::to_string(j.get<uint64_t>());
    if (j.is_number_float()) {
        std::ostringstream oss;
        oss << j.get<double>();
        return oss.str();
    }
    return j.dump();
}

bool JsonToBool(const nlohmann::json& j, bool fallback) {
    if (j.is_boolean()) return j.get<bool>();
    if (j.is_number()) return j.get<double>() != 0.0;
    if (j.is_string()) {
        std::string s = ToLowerAscii(j.get<std::string>());
        if (s == "true" || s == "1" || s == "yes" || s == "on") return true;
        if (s == "false" || s == "0" || s == "no" || s == "off") return false;
    }
    return fallback;
}

bool TryJsonToDouble(const nlohmann::json& j, double& out) {
    if (j.is_number()) {
        out = j.get<double>();
        return true;
    }
    if (j.is_string()) {
        try {
            out = std::stod(j.get<std::string>());
            return true;
        } catch (...) {
            return false;
        }
    }
    if (j.is_boolean()) {
        out = j.get<bool>() ? 1.0 : 0.0;
        return true;
    }
    return false;
}

// Recursively substitutes Wallpaper Engine `"user": "<prop>"` / `"user": {"name": "...", "condition": "..."}`
// bindings inside scene.json before passing it to WPSceneParser (case-insensitive property key lookup).
void ApplyUserPropertiesRecursive(
    nlohmann::json&                                      node,
    const std::unordered_map<std::string, nlohmann::json>& userPropsLower) {
    if (node.is_array()) {
        for (auto& el : node) ApplyUserPropertiesRecursive(el, userPropsLower);
        return;
    }
    if (! node.is_object()) return;

    auto applyTypedValue = [](nlohmann::json& dest, const nlohmann::json& ov) {
        if (dest.is_boolean()) {
            dest = JsonToBool(ov, dest.get<bool>());
        } else if (dest.is_number()) {
            double d = 0.0;
            if (TryJsonToDouble(ov, d)) dest = d;
        } else if (dest.is_string()) {
            std::string orig = dest.get<std::string>();
            if (ov.is_number()) {
                // If original string is a multi-component vector like "1 1" or "1 1 1" and override is a scalar slider,
                // replicate the scalar across components so WPJson's array parser succeeds.
                std::istringstream iss(orig);
                std::string        tok;
                int                compCount = 0;
                bool               allNums   = true;
                while (iss >> tok) {
                    ++compCount;
                    try {
                        std::size_t idx = 0;
                        (void)std::stod(tok, &idx);
                        if (idx != tok.size()) allNums = false;
                    } catch (...) {
                        allNums = false;
                    }
                }
                if (allNums && compCount >= 2 && compCount <= 4) {
                    std::string s = JsonScalarToString(ov);
                    std::string joined;
                    for (int i = 0; i < compCount; ++i) {
                        if (i > 0) joined.push_back(' ');
                        joined += s;
                    }
                    dest = joined;
                    return;
                }
            }
            dest = JsonScalarToString(ov);
        } else {
            dest = ov;
        }
    };

    if (node.contains("user")) {
        const auto& u = node["user"];
        if (u.is_string()) {
            auto it = userPropsLower.find(ToLowerAscii(u.get<std::string>()));
            if (it != userPropsLower.end()) {
                if (node.contains("value")) {
                    applyTypedValue(node["value"], it->second);
                } else {
                    node["value"] = it->second;
                }
            }
        } else if (u.is_object() && u.contains("name") && u["name"].is_string()) {
            auto it = userPropsLower.find(ToLowerAscii(u["name"].get<std::string>()));
            if (it != userPropsLower.end()) {
                const auto& ov = it->second;
                if (u.contains("condition")) {
                    std::string cond = JsonScalarToString(u["condition"]);
                    std::string cur  = JsonScalarToString(ov);
                    bool        eq   = (ToLowerAscii(cur) == ToLowerAscii(cond));
                    if (! eq && (cond == "true" || cond == "false" || cond == "1" || cond == "0")) {
                        eq = (JsonToBool(ov, false) == JsonToBool(u["condition"], false));
                    }
                    node["value"] = eq;
                } else if (node.contains("value")) {
                    applyTypedValue(node["value"], ov);
                } else {
                    node["value"] = ov;
                }
            }
        }
    }

    for (auto it = node.begin(); it != node.end(); ++it) {
        if (it.key() == "user") continue;
        ApplyUserPropertiesRecursive(it.value(), userPropsLower);
    }
}

std::string ApplyUserPropsToSceneSource(const std::string& rawSceneSrc,
                                        const std::string& userPropsJson) {
    if (userPropsJson.empty() || userPropsJson == "{}") return rawSceneSrc;
    try {
        auto props = nlohmann::json::parse(userPropsJson);
        if (! props.is_object() || props.empty()) return rawSceneSrc;

        std::unordered_map<std::string, nlohmann::json> lowerMap;
        for (auto it = props.begin(); it != props.end(); ++it) {
            lowerMap[ToLowerAscii(it.key())] = it.value();
        }

        auto sceneJson = nlohmann::json::parse(rawSceneSrc);
        ApplyUserPropertiesRecursive(sceneJson, lowerMap);
        return sceneJson.dump();
    } catch (const std::exception& ex) {
        LOG_ERROR("ApplyUserPropsToSceneSource warning: %s", ex.what());
        return rawSceneSrc;
    }
}

std::filesystem::path FindVideoFile(const std::filesystem::path& dirPath,
                                    const std::string&           entryFile) {
    if (! entryFile.empty()) {
        auto direct = dirPath / wallpaper::fs::Utf8ToFsPath(entryFile);
        if (std::filesystem::exists(direct) && std::filesystem::is_regular_file(direct))
            return direct;
    }
    static const char* kExts[] = { ".mp4", ".m4v", ".mov", ".wmv", ".webm", ".mkv", ".avi" };
    std::error_code    ec;
    for (const auto& entry : std::filesystem::directory_iterator(dirPath, ec)) {
        if (! entry.is_regular_file(ec)) continue;
        std::string ext = ToLowerAscii(wallpaper::fs::FsPathToUtf8(entry.path().extension()));
        for (const char* k : kExts) {
            if (ext == k) return entry.path();
        }
    }
    return {};
}

} // namespace

RendererEngine::RendererEngine()
    : m_parser(std::make_unique<wallpaper::WPSceneParser>()),
      m_sound(std::make_unique<wallpaper::audio::SoundManager>()),
      m_render(std::make_unique<wallpaper::vulkan::VulkanRender>()),
      m_video(std::make_unique<VideoPlayerWin32>()),
      m_web(std::make_unique<WebWallpaperWin32>()),
      m_audio(std::make_unique<WasapiAudioAnalyzer>()),
      m_text(std::make_unique<TextLayerRenderer>()),
      m_scripts(std::make_unique<SceneScriptEngine>()) {}

RendererEngine::~RendererEngine() { Shutdown(); }

void RendererEngine::HandleVulkanFrame(const uint8_t* bgra, uint32_t width, uint32_t height,
                                       uint32_t stride) {
    if (! bgra) return;
    const bool hasText = (m_text && m_text->HasVisibleLayers() && m_scene);

    auto compositeText = [&](uint8_t* dstBgra, uint32_t dstStride) {
        double camW = static_cast<double>(m_scene->ortho[0]);
        double camH = static_cast<double>(m_scene->ortho[1]);
        auto   itC  = m_scene->cameras.find("global");
        if (itC != m_scene->cameras.end() && itC->second) {
            camW = itC->second->Width();
            camH = itC->second->Height();
        }
        double renderScale = 1.0;
        if (m_logicalWidth > 0 && m_logicalHeight > 0 &&
            (width != m_logicalWidth || height != m_logicalHeight)) {
            double sx   = static_cast<double>(width) / static_cast<double>(m_logicalWidth);
            double sy   = static_cast<double>(height) / static_cast<double>(m_logicalHeight);
            renderScale = std::clamp(std::min(sx, sy), 0.25, 1.0);
        }
        m_text->CompositeOntoBgra(dstBgra,
                                  width,
                                  height,
                                  dstStride,
                                  static_cast<double>(m_scene->ortho[0]),
                                  static_cast<double>(m_scene->ortho[1]),
                                  camW,
                                  camH,
                                  renderScale);
    };

    // Fast path: write directly into SHM back slot and composite text in-place (zero extra frame copy).
    if (m_shm != nullptr && m_shm->IsOpen()) {
        uint8_t* dst       = nullptr;
        uint32_t dstStride = 0;
        if (m_shm->AcquireBackSlot(width, height, dst, dstStride)) {
            const std::size_t slotBytes = static_cast<std::size_t>(dstStride) * height;
            if (stride == dstStride) {
                std::memcpy(dst, bgra, slotBytes);
            } else {
                for (uint32_t y = 0; y < height; ++y) {
                    std::memcpy(dst + static_cast<std::size_t>(y) * dstStride,
                                bgra + static_cast<std::size_t>(y) * stride,
                                dstStride);
                }
            }
            if (hasText) {
                compositeText(dst, dstStride);
            }
            m_shm->CommitBackSlot();
            return;
        }
    }

    if (! m_frameConsumer) return;
    if (hasText) {
        const uint32_t tightStride = width * 4;
        m_compositeBgra.resize(static_cast<std::size_t>(tightStride) * height);
        if (stride == tightStride) {
            std::memcpy(m_compositeBgra.data(), bgra, m_compositeBgra.size());
        } else {
            for (uint32_t y = 0; y < height; ++y) {
                std::memcpy(m_compositeBgra.data() + static_cast<std::size_t>(y) * tightStride,
                            bgra + static_cast<std::size_t>(y) * stride,
                            tightStride);
            }
        }
        compositeText(m_compositeBgra.data(), tightStride);
        m_frameConsumer(m_compositeBgra.data(), width, height, tightStride);
    } else {
        m_frameConsumer(bgra, width, height, stride);
    }
}

void RendererEngine::SetShmWriter(ShmWriter* shm) { m_shm = shm; }

void RendererEngine::SetFrameConsumer(FrameConsumer consumer) {
    m_frameConsumer = std::move(consumer);
    if (m_render) {
        m_render->setFrameCallback(
            [this](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) {
                HandleVulkanFrame(bgra, w, h, stride);
            });
    }
    if (m_video) m_video->SetFrameConsumer(m_frameConsumer);
    if (m_web) m_web->SetFrameConsumer(m_frameConsumer);
}

void RendererEngine::SetPaused(bool paused) {
    m_paused = paused;
    if (m_audio) m_audio->SetPaused(paused || m_isVideo);
    if (m_isWeb && m_web) m_web->SetPaused(paused);
}

void RendererEngine::SetAudioCapturePaused(bool paused) {
    if (m_audio) m_audio->SetPaused(paused);
}

void RendererEngine::InjectTestAudioTone(float frequencyHz, float amplitude) {
    if (! m_audio) return;
    constexpr std::size_t kSamples    = 1024;
    constexpr float       kSampleRate = 48000.0f;
    // Rich full-band stereo chord (sub-bass, bass, low-mid, vocals, presence, air) so both bass-only
    // and stereo full-spectrum visualizers respond accurately during offline verification.
    static constexpr float kFreqs[] = { 55.0f, 95.0f, 150.0f, 240.0f, 420.0f, 820.0f, 1650.0f, 3400.0f, 6800.0f };
    static constexpr float kGainL[] = { 1.15f, 1.00f, 0.90f,  0.80f,  0.75f,  0.65f,  0.55f,   0.50f,   0.45f };
    static constexpr float kGainR[] = { 0.95f, 1.15f, 0.80f,  0.95f,  0.65f,  0.80f,  0.70f,   0.60f,   0.55f };
    std::array<float, kSamples> pcmL {};
    std::array<float, kSamples> pcmR {};
    for (std::size_t i = 0; i < kSamples; ++i) {
        float t  = static_cast<float>(i) / kSampleRate;
        float sL = std::sin(2.0f * 3.14159265f * frequencyHz * t) * 0.7f;
        float sR = std::sin(2.0f * 3.14159265f * (frequencyHz * 1.25f) * t) * 0.7f;
        for (std::size_t k = 0; k < sizeof(kFreqs) / sizeof(kFreqs[0]); ++k) {
            float w = std::sin(2.0f * 3.14159265f * kFreqs[k] * t);
            sL += w * kGainL[k];
            sR += w * kGainR[k];
        }
        pcmL[i] = amplitude * (sL / 5.5f);
        pcmR[i] = amplitude * (sR / 5.5f);
    }
    for (int k = 0; k < 8; ++k) {
        m_audio->FeedPcmSamples(pcmL.data(), pcmR.data(), kSamples);
    }
}

bool RendererEngine::InitVulkanIfNeeded(uint32_t width, uint32_t height, std::string& outError) {
    GpuDeviceInfo chosenGpu {};
    bool          hasChosenGpu = ResolvePreferredVulkanGpu(m_lastReq.gpu, chosenGpu);

    if (m_render->inited()) {
        bool gpuChanged = hasChosenGpu && (! m_hasActiveVulkanUuid || m_activeVulkanUuid != chosenGpu.uuid);
        if (! gpuChanged) {
            if (hasChosenGpu) {
                m_activeGpuName = chosenGpu.name;
                if (chosenGpu.luidValid) {
                    m_hasActiveLuid  = true;
                    m_activeLuidHigh = chosenGpu.luidHigh;
                    m_activeLuidLow  = chosenGpu.luidLow;
                }
            }
            if (m_width != width || m_height != height) {
                if (! m_render->resizeOffscreen(width, height)) {
                    outError = "Vulkan offscreen resize failed";
                    return false;
                }
                m_width  = width;
                m_height = height;
            }
            return true;
        }
        // Recreate Vulkan renderer on newly selected GPU
        if (m_rg) {
            m_render->clearLastRenderGraph();
            m_rg.reset();
        }
        m_scene.reset();
        m_render->destroy();
        m_render = std::make_unique<wallpaper::vulkan::VulkanRender>();
        m_hasActiveVulkanUuid = false;
    }

    wallpaper::RenderInitInfo info {};
    info.enable_valid_layer = false;
    info.offscreen          = true;
    info.offscreen_tiling   = wallpaper::TexTiling::OPTIMAL;
    info.width              = static_cast<uint16_t>(std::clamp<uint32_t>(width, 64, 4096));
    info.height             = static_cast<uint16_t>(std::clamp<uint32_t>(height, 64, 4096));
    if (hasChosenGpu && ! chosenGpu.uuidHex.empty()) {
        info.uuid = std::span<const std::uint8_t>(chosenGpu.uuid.data(), chosenGpu.uuid.size());
    }

    m_render->setFrameCallback(
        [this](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) {
            HandleVulkanFrame(bgra, w, h, stride);
        });
    if (! m_render->init(info)) {
        outError = "Failed to initialize headless Vulkan device";
        return false;
    }

    if (hasChosenGpu) {
        m_activeVulkanUuid    = chosenGpu.uuid;
        m_hasActiveVulkanUuid = true;
        m_activeGpuName       = chosenGpu.name;
        if (chosenGpu.luidValid) {
            m_hasActiveLuid  = true;
            m_activeLuidHigh = chosenGpu.luidHigh;
            m_activeLuidLow  = chosenGpu.luidLow;
        }
        LOG_INFO("RendererEngine selected Vulkan GPU: %s (vendor=0x%04X device=0x%04X)",
                 chosenGpu.name.c_str(),
                 chosenGpu.vendorId,
                 chosenGpu.deviceId);
    }

    m_width  = width;
    m_height = height;
    return true;
}

void RendererEngine::ClearSceneVideoTextures() {
    for (auto& vt : m_sceneVideoTextures) {
        if (vt.player) vt.player->Close();
        if (! vt.tempFile.empty()) {
            std::error_code ec;
            std::filesystem::remove(vt.tempFile, ec);
        }
    }
    m_sceneVideoTextures.clear();
}

void RendererEngine::SetFitMode(const std::string& fitMode) {
    int parsed = ParseFitModeInt(fitMode);
    if (m_fitMode == parsed) return;
    m_fitMode = parsed;
    if (! m_loaded) return;
    if (m_isVideo) {
        if (m_video) m_video->SetFitMode(m_fitMode);
    } else if (m_isWeb) {
        if (m_web) m_web->SetFitMode(m_fitMode);
    } else if (m_scene && m_render) {
        m_render->UpdateCameraFillMode(*m_scene, ToWallpaperFillMode(m_fitMode));
    }
}

void RendererEngine::SetTargetFps(uint32_t fps) {
    m_targetFps = std::clamp<uint32_t>(fps, 1u, 60u);
    if (m_web) m_web->SetTargetFps(m_targetFps);
}

bool RendererEngine::RebuildSceneFromCachedSource(std::string& outError,
                                                  std::unique_ptr<wallpaper::fs::VFS> existingVfs) {
    if (m_rawSceneSrc.empty()) {
        outError = "No cached scene source available";
        return false;
    }

    std::unique_ptr<wallpaper::fs::VFS> pVfs = std::move(existingVfs);
    if (! pVfs) {
        pVfs = std::make_unique<wallpaper::fs::VFS>();
        if (! pVfs->Mount("/assets", wallpaper::fs::CreatePhysicalFs(m_lastReq.assets), "assets")) {
            outError = "Failed to mount Wallpaper Engine assets directory";
            return false;
        }
        if (! m_pkgPathUtf8.empty()) {
            if (! pVfs->Mount("/assets", wallpaper::fs::WPPkgFs::CreatePkgFs(m_pkgPathUtf8), "pkg")) {
                LOG_ERROR("Failed to mount pkg file: %s", m_pkgPathUtf8.c_str());
            }
        }
        pVfs->Mount("/assets", wallpaper::fs::CreatePhysicalFs(m_lastReq.dir), "dir");
    }

    ClearSceneVideoTextures();
    if (m_scripts) m_scripts->Reset();
    if (m_text) m_text->Clear();
    if (m_rg) {
        m_render->clearLastRenderGraph();
        m_rg.reset();
    }
    m_scene.reset();

    // Register embedded MP4 video-texture decoder hook for Scene TEXB0004 video textures
    wchar_t tempBuf[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBuf);
    const DWORD selfPid = GetCurrentProcessId();
    static std::once_flag s_cleanupOnce;
    std::call_once(s_cleanupOnce, [&]() { CleanupStaleTempVideoTexFiles(tempBuf, selfPid); });

    struct VideoTexCbGuard {
        ~VideoTexCbGuard() { wallpaper::WPTexImageParser::SetVideoTexDecodeCallback({}); }
    } videoTexCbGuard;

    wallpaper::WPTexImageParser::SetVideoTexDecodeCallback(
        [this, tempRoot = std::wstring(tempBuf), selfPid](
            const std::string& texKey, const uint8_t* mp4Bytes, std::size_t mp4Size,
            int32_t targetW, int32_t targetH, std::vector<uint8_t>& outFirstFrameRgba,
            int32_t& outW, int32_t& outH) -> bool {
            // Reuse existing decoder if already active for this texture key (e.g. during Resize)
            for (auto& existing : m_sceneVideoTextures) {
                if (existing.texKey == texKey && existing.player && existing.player->IsOpen() &&
                    ! existing.lastRgba.empty()) {
                    outFirstFrameRgba = existing.lastRgba;
                    outW              = static_cast<int32_t>(existing.width);
                    outH              = static_cast<int32_t>(existing.height);
                    return true;
                }
            }

            const std::size_t idx = m_sceneVideoTextures.size();
            std::wstring      tmpPath =
                tempRoot + L"LcdFusion_WpeTexVid_" + std::to_wstring(selfPid) + L"_" +
                std::to_wstring(idx) + L".mp4";
            {
                std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
                if (! ofs) {
                    LOG_ERROR("Failed to write embedded video texture temp file for \"%s\"", texKey.c_str());
                    return false;
                }
                ofs.write(reinterpret_cast<const char*>(mp4Bytes), static_cast<std::streamsize>(mp4Size));
                if (! ofs.good()) return false;
            }

            SceneVideoTexture vt {};
            vt.texKey   = texKey;
            vt.tempFile = tmpPath;
            int32_t cappedW = std::max<int32_t>(2, targetW);
            int32_t cappedH = std::max<int32_t>(2, targetH);
            const int32_t maxEdge =
                static_cast<int32_t>(std::clamp<uint32_t>(std::max(m_width, m_height), 480u, 1280u));
            if (cappedW > maxEdge || cappedH > maxEdge) {
                double s = static_cast<double>(maxEdge) /
                           static_cast<double>(std::max(cappedW, cappedH));
                cappedW = std::max<int32_t>(2, static_cast<int32_t>(std::lround(cappedW * s)) & ~1);
                cappedH = std::max<int32_t>(2, static_cast<int32_t>(std::lround(cappedH * s)) & ~1);
            }
            vt.width    = static_cast<uint32_t>(cappedW);
            vt.height   = static_cast<uint32_t>(cappedH);
            vt.player   = std::make_unique<VideoPlayerWin32>();
            vt.player->SetFitMode(2);      // exact stretch to aspect-matched targetW x targetH
            vt.player->SetOutputRgba(true); // RGBA8 for Vulkan texture upload
            if (m_hasActiveLuid && ! m_lastReq.gpu.IsAuto()) {
                vt.player->SetGpuAdapterLuid(true, m_activeLuidHigh, m_activeLuidLow);
            }

            std::vector<uint8_t> firstFrame;
            vt.player->SetFrameConsumer(
                [&firstFrame](const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t stride) {
                    const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
                    firstFrame.resize(rowBytes * h);
                    for (uint32_t y = 0; y < h; ++y) {
                        std::memcpy(firstFrame.data() + static_cast<std::size_t>(y) * rowBytes,
                                    rgba + static_cast<std::size_t>(y) * stride,
                                    rowBytes);
                    }
                });

            std::string vidErr;
            std::string tmpUtf8 = wallpaper::fs::FsPathToUtf8(std::filesystem::path(tmpPath));
            if (! vt.player->Open(tmpUtf8, vt.width, vt.height, vidErr) ||
                ! vt.player->RenderFrame(0.0) || firstFrame.empty()) {
                LOG_ERROR("Embedded video texture \"%s\" open/decode failed: %s", texKey.c_str(), vidErr.c_str());
                vt.player->Close();
                std::error_code remEc;
                std::filesystem::remove(tmpPath, remEc);
                return false;
            }

            vt.lastRgba       = firstFrame;
            outFirstFrameRgba = std::move(firstFrame);
            outW              = static_cast<int32_t>(vt.width);
            outH              = static_cast<int32_t>(vt.height);

            // Rebind consumer to write into stable slot inside m_sceneVideoTextures
            const std::size_t slotIdx = m_sceneVideoTextures.size();
            m_sceneVideoTextures.push_back(std::move(vt));
            m_sceneVideoTextures[slotIdx].player->SetFrameConsumer(
                [this, slotIdx](const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t stride) {
                    if (slotIdx >= m_sceneVideoTextures.size()) return;
                    auto&             slot     = m_sceneVideoTextures[slotIdx];
                    const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
                    slot.lastRgba.resize(rowBytes * h);
                    for (uint32_t y = 0; y < h; ++y) {
                        std::memcpy(slot.lastRgba.data() + static_cast<std::size_t>(y) * rowBytes,
                                    rgba + static_cast<std::size_t>(y) * stride,
                                    rowBytes);
                    }
                    slot.width  = w;
                    slot.height = h;
                    slot.dirty  = true;
                });

            LOG_INFO("Embedded MP4 video texture \"%s\" decoded (%dx%d, %.1f MB)",
                     texKey.c_str(),
                     outW,
                     outH,
                     static_cast<double>(mp4Size) / (1024.0 * 1024.0));
            return true;
        });

    std::string effectiveSrc = ApplyUserPropsToSceneSource(m_rawSceneSrc, m_userPropsJson);
    m_lastEffectiveSceneSrc  = effectiveSrc;
    m_scene                  = m_parser->Parse(m_sceneId, effectiveSrc, *pVfs, *m_sound);
    if (! m_scene) {
        outError = "WPSceneParser failed to parse scene";
        return false;
    }
    m_scene->vfs.swap(pVfs);

    m_rg = wallpaper::sceneToRenderGraph(*m_scene);
    if (! m_rg) {
        outError = "Failed to build render graph from scene";
        return false;
    }

    m_render->compileRenderGraph(*m_scene, *m_rg);
    m_render->UpdateCameraFillMode(*m_scene, ToWallpaperFillMode(m_fitMode));

    if (m_text && m_scene->vfs) {
        m_text->LoadFromSceneJson(effectiveSrc, *m_scene->vfs);
    }
    if (m_scripts && m_text) {
        m_scripts->Load(effectiveSrc, m_userPropsJson, *m_scene, *m_text);
    }
    return true;
}

bool RendererEngine::Load(const LoadRequest& req, std::string& outError, std::string& outCode) {
    m_loaded  = false;
    m_isVideo = false;
    m_isWeb   = false;
    outCode   = "LOAD_FAILED";

    try {
        if (req.dir.empty()) {
            outError = "Wallpaper directory is empty";
            return false;
        }

        const auto dirPath = wallpaper::fs::Utf8ToFsPath(req.dir);
        if (! std::filesystem::exists(dirPath)) {
            outError = "Wallpaper directory not found: " + req.dir;
            return false;
        }

        // Parse project.json to determine wallpaper type, entry file, and default properties.
        std::string    wpType    = "scene";
        std::string    entryFile = "scene.json";
        nlohmann::json mergedProps = nlohmann::json::object();

        const auto projPath = dirPath / "project.json";
        if (std::filesystem::exists(projPath)) {
            std::string projText = ReadFileUtf8(projPath);
            if (! projText.empty()) {
                try {
                    auto j = nlohmann::json::parse(projText);
                    if (j.contains("type") && j["type"].is_string()) {
                        std::string t = ToLowerAscii(j["type"].get<std::string>());
                        if (! t.empty()) wpType = t;
                    }
                    if (j.contains("file") && j["file"].is_string()) {
                        std::string f = j["file"].get<std::string>();
                        if (! f.empty()) entryFile = f;
                    }
                    if (j.contains("general") && j["general"].is_object() &&
                        j["general"].contains("properties") &&
                        j["general"]["properties"].is_object()) {
                        for (auto it = j["general"]["properties"].begin();
                             it != j["general"]["properties"].end();
                             ++it) {
                            if (it.value().is_object() && it.value().contains("value")) {
                                mergedProps[it.key()] = it.value()["value"];
                            }
                        }
                    }
                } catch (const std::exception& ex) {
                    LOG_ERROR("project.json parse warning: %s", ex.what());
                }
            }
        }

        // Merge any caller-supplied property overrides from load request.
        if (! req.initialPropsJson.empty()) {
            try {
                auto overrides = nlohmann::json::parse(req.initialPropsJson);
                if (overrides.is_object()) {
                    for (auto it = overrides.begin(); it != overrides.end(); ++it) {
                        mergedProps[it.key()] = it.value();
                    }
                }
            } catch (const std::exception& ex) {
                LOG_ERROR("initial props parse warning: %s", ex.what());
            }
        }

        m_lastReq       = req;
        const uint32_t reqLogW = req.logicalWidth > 0 ? req.logicalWidth : req.width;
        const uint32_t reqLogH = req.logicalHeight > 0 ? req.logicalHeight : req.height;
        m_logicalWidth  = reqLogW;
        m_logicalHeight = reqLogH;
        m_userPropsJson = mergedProps.dump();
        m_fitMode       = ParseFitModeInt(req.fitMode);
        m_targetFps     = std::clamp<uint32_t>(req.fps, 1u, 60u);
        m_activeGpuName.clear();
        m_hasActiveLuid  = false;
        m_activeLuidHigh = 0;
        m_activeLuidLow  = 0;

        int32_t     dxgiLuidHigh = 0;
        uint32_t    dxgiLuidLow  = 0;
        std::string dxgiGpuName;
        bool        hasPreferredDxgi =
            ResolvePreferredDxgiAdapterLuid(req.gpu, dxgiLuidHigh, dxgiLuidLow, dxgiGpuName);
        if (hasPreferredDxgi) {
            m_hasActiveLuid  = true;
            m_activeLuidHigh = dxgiLuidHigh;
            m_activeLuidLow  = dxgiLuidLow;
            m_activeGpuName  = dxgiGpuName;
        }
        DIAG_INFO("Engine", "Load wpType=\"%s\" entry=\"%s\" hasPreferredDxgi=%d gpu=\"%s\" luid=%d:%u",
                  wpType.c_str(), entryFile.c_str(), hasPreferredDxgi ? 1 : 0,
                  dxgiGpuName.c_str(), dxgiLuidHigh, dxgiLuidLow);

        // ---- Native Video Wallpaper Path (Windows Media Foundation x64) ----
        if (wpType == "video") {
            ClearSceneVideoTextures();
            if (m_web) m_web->Close();
            if (m_scripts) m_scripts->Reset();
            if (m_text) m_text->Clear();
            if (m_rg) {
                m_render->clearLastRenderGraph();
                m_rg.reset();
            }
            m_scene.reset();
            m_rawSceneSrc.clear();
            m_lastEffectiveSceneSrc.clear();
            m_pkgPathUtf8.clear();
            if (m_audio) m_audio->SetPaused(true);

            auto videoPath = FindVideoFile(dirPath, entryFile);
            if (videoPath.empty()) {
                outCode  = "LOAD_FAILED";
                outError = "Video file not found in wallpaper directory: " + entryFile;
                return false;
            }

            m_video->SetFrameConsumer(m_frameConsumer);
            m_video->SetFitMode(m_fitMode);
            m_video->SetOutputRgba(false);
            m_video->SetGpuAdapterLuid(hasPreferredDxgi, dxgiLuidHigh, dxgiLuidLow);
            std::string videoUtf8 = wallpaper::fs::FsPathToUtf8(videoPath);
            if (! m_video->Open(videoUtf8, req.width, req.height, outError)) {
                outCode = "VIDEO_OPEN_FAILED";
                return false;
            }

            m_width   = req.width;
            m_height  = req.height;
            m_isVideo = true;
            m_loaded  = true;
            outCode.clear();
            return true;
        }

        // ---- Web Wallpaper Path (System Microsoft Edge WebView2 x64 Offscreen) ----
        if (wpType == "web") {
            ClearSceneVideoTextures();
            if (m_video) m_video->Close();
            if (m_scripts) m_scripts->Reset();
            if (m_text) m_text->Clear();
            if (m_rg) {
                m_render->clearLastRenderGraph();
                m_rg.reset();
            }
            m_scene.reset();
            m_rawSceneSrc.clear();
            m_lastEffectiveSceneSrc.clear();
            m_pkgPathUtf8.clear();

            std::string webEntry = entryFile.empty() ? "index.html" : entryFile;
            auto        entryPath = dirPath / wallpaper::fs::Utf8ToFsPath(webEntry);
            if (! std::filesystem::exists(entryPath)) {
                auto fallbackHtml = dirPath / "index.html";
                if (std::filesystem::exists(fallbackHtml)) {
                    webEntry = "index.html";
                } else {
                    outCode  = "LOAD_FAILED";
                    outError = "Web wallpaper entry file not found: " + webEntry;
                    return false;
                }
            }

            m_web->SetFrameConsumer(m_frameConsumer);
            m_web->SetFitMode(m_fitMode);
            m_web->SetTargetFps(m_targetFps);
            m_web->SetGpuAdapterLuid(hasPreferredDxgi, dxgiLuidHigh, dxgiLuidLow);
            if (! m_web->Open(req.dir, webEntry, req.width, req.height, m_userPropsJson, outError, outCode, reqLogW, reqLogH)) {
                return false;
            }
            if (! m_lastSensorsJson.empty()) {
                m_web->SetSensors(m_lastSensorsJson);
            }

            if (m_audio) {
                m_audio->SetPaused(m_paused);
                m_audio->Start();
            }

            m_width  = req.width;
            m_height = req.height;
            m_isWeb  = true;
            m_loaded = true;
            outCode.clear();
            return true;
        }

        if (wpType != "scene") {
            outCode  = "UNSUPPORTED_TYPE";
            outError = "Wallpaper type '" + wpType + "' is not supported (Scene/Video/Web supported)";
            return false;
        }

        // ---- Scene Wallpaper Path (Headless Vulkan + WASAPI Audio FFT) ----
        if (m_web) m_web->Close();
        m_video->Close();

        if (req.assets.empty()) {
            outError = "Wallpaper Engine assets directory is empty";
            return false;
        }
        const auto assetsPath = wallpaper::fs::Utf8ToFsPath(req.assets);
        if (! std::filesystem::exists(assetsPath)) {
            outError = "Wallpaper Engine assets directory not found: " + req.assets;
            return false;
        }

        if (! InitVulkanIfNeeded(req.width, req.height, outError)) {
            outCode = "VULKAN_INIT_FAILED";
            return false;
        }

        if (! m_sound->IsInited()) {
            m_sound->Init();
        } else {
            m_sound->UnMountAll();
        }

        std::filesystem::path entryFs = wallpaper::fs::Utf8ToFsPath(entryFile);
        std::filesystem::path pkgFs   = dirPath / entryFs;
        pkgFs.replace_extension(".pkg");
        if (! std::filesystem::exists(pkgFs)) {
            std::filesystem::path fallbackPkg = dirPath / "scene.pkg";
            if (std::filesystem::exists(fallbackPkg)) pkgFs = fallbackPkg;
        }
        m_pkgPathUtf8 = std::filesystem::exists(pkgFs) ? wallpaper::fs::FsPathToUtf8(pkgFs) : "";

        // Mount VFS once to read raw scene.json and reuse it directly in RebuildSceneFromCachedSource.
        auto probeVfs = std::make_unique<wallpaper::fs::VFS>();
        if (! probeVfs->Mount("/assets", wallpaper::fs::CreatePhysicalFs(req.assets), "assets")) {
            outError = "Failed to mount Wallpaper Engine assets directory";
            return false;
        }
        if (! m_pkgPathUtf8.empty()) {
            if (! probeVfs->Mount("/assets", wallpaper::fs::WPPkgFs::CreatePkgFs(m_pkgPathUtf8), "pkg")) {
                LOG_ERROR("Failed to mount pkg file: %s", m_pkgPathUtf8.c_str());
            }
        }
        probeVfs->Mount("/assets", wallpaper::fs::CreatePhysicalFs(req.dir), "dir");

        std::string entryName = wallpaper::fs::FsPathToUtf8(entryFs.filename());
        std::string scenePath = "/assets/" + entryName;
        if (! probeVfs->Contains(scenePath)) scenePath = "/assets/scene.json";

        m_rawSceneSrc.clear();
        if (probeVfs->Contains(scenePath)) {
            auto f = probeVfs->Open(scenePath);
            if (f) m_rawSceneSrc = f->ReadAllStr();
        }
        if (m_rawSceneSrc.empty()) {
            outError = "scene.json not found in wallpaper package or directory";
            return false;
        }

        m_sceneId = wallpaper::fs::FsPathToUtf8(dirPath.filename());
        if (! RebuildSceneFromCachedSource(outError, std::move(probeVfs))) {
            return false;
        }

        if (m_audio) {
            m_audio->SetPaused(m_paused);
            m_audio->Start();
        }

        m_loaded = true;
        outCode.clear();
        return true;
    } catch (const std::exception& ex) {
        outError = std::string("Exception during scene load: ") + ex.what();
        return false;
    } catch (...) {
        outError = "Unknown exception during scene load";
        return false;
    }
}

bool RendererEngine::Resize(uint32_t width, uint32_t height, std::string& outError,
                            uint32_t logicalWidth, uint32_t logicalHeight) {
    const uint32_t logW = logicalWidth > 0 ? logicalWidth : width;
    const uint32_t logH = logicalHeight > 0 ? logicalHeight : height;

    if (m_isWeb) {
        if (! m_web || ! m_web->IsOpen()) {
            outError = "Web wallpaper renderer not initialized";
            return false;
        }
        if (width == m_width && height == m_height && logW == m_logicalWidth && logH == m_logicalHeight) return true;
        if (! m_web->Resize(width, height, logW, logH)) {
            outError = "Web wallpaper resize failed";
            return false;
        }
        m_width         = width;
        m_height        = height;
        m_logicalWidth  = logW;
        m_logicalHeight = logH;
        return true;
    }

    if (m_isVideo) {
        if (! m_video || ! m_video->IsOpen()) {
            outError = "Video renderer not initialized";
            return false;
        }
        m_logicalWidth  = logW;
        m_logicalHeight = logH;
        if (width == m_width && height == m_height) return true;
        if (! m_video->Resize(width, height)) {
            outError = "Video resize failed";
            return false;
        }
        m_width  = width;
        m_height = height;
        return true;
    }

    if (! m_render || ! m_render->inited()) {
        outError = "Renderer not initialized";
        return false;
    }
    m_logicalWidth  = logW;
    m_logicalHeight = logH;
    if (width == m_width && height == m_height) {
        return true;
    }

    try {
        if (m_rg) {
            m_render->clearLastRenderGraph();
            m_rg.reset();
        }
        if (! m_render->resizeOffscreen(width, height)) {
            outError = "Failed to resize Vulkan offscreen swapchain";
            return false;
        }
        m_width  = width;
        m_height = height;

        if (m_scene) {
            m_rg = wallpaper::sceneToRenderGraph(*m_scene);
            if (! m_rg) {
                outError = "Failed to rebuild render graph on resize";
                return false;
            }
            m_render->compileRenderGraph(*m_scene, *m_rg);
            m_render->UpdateCameraFillMode(*m_scene, ToWallpaperFillMode(m_fitMode));
        }
        return true;
    } catch (const std::exception& ex) {
        outError = std::string("Exception during resize: ") + ex.what();
        return false;
    }
}

bool RendererEngine::SetProperties(const std::string& propsJson, std::string& outError) {
    try {
        auto incoming = nlohmann::json::parse(propsJson);
        if (! incoming.is_object()) {
            outError = "props.values must be a JSON object";
            return false;
        }
        auto merged = m_userPropsJson.empty() ? nlohmann::json::object()
                                              : nlohmann::json::parse(m_userPropsJson);
        if (! merged.is_object()) merged = nlohmann::json::object();
        for (auto it = incoming.begin(); it != incoming.end(); ++it) {
            merged[it.key()] = it.value();
        }
        m_userPropsJson = merged.dump();

        if (! m_loaded || m_isVideo) {
            return true;
        }
        if (m_isWeb) {
            if (m_web) m_web->SetProperties(propsJson);
            return true;
        }
        if (m_rawSceneSrc.empty()) {
            return true;
        }
        std::string nextEffective = ApplyUserPropsToSceneSource(m_rawSceneSrc, m_userPropsJson);
        if (nextEffective == m_lastEffectiveSceneSrc) {
            if (m_scripts) {
                m_scripts->ApplyUserProperties(propsJson);
            }
            return true;
        }
        return RebuildSceneFromCachedSource(outError);
    } catch (const std::exception& ex) {
        outError = std::string("Failed to apply properties: ") + ex.what();
        return false;
    }
}

void RendererEngine::SetSensors(const std::string& sensorsJson) {
    if (sensorsJson.empty()) return;
    m_lastSensorsJson = sensorsJson;
    if (m_loaded && m_isWeb && m_web && m_web->IsOpen()) {
        m_web->SetSensors(sensorsJson);
    }
}

bool RendererEngine::RenderFrame(double deltaSec) {
    if (! m_loaded) return false;

    if (m_isVideo) {
        return m_video && m_video->RenderFrame(deltaSec);
    }

    if (m_isWeb) {
        if (! m_web) return false;
        if (m_audio) {
            AudioSpectrumData spec {};
            m_audio->GetSpectrum(spec);
            m_web->FeedAudioSpectrum(spec);
        }
        return m_web->RenderFrame(deltaSec);
    }

    if (! m_scene || ! m_render || ! m_rg) return false;
    try {
        AudioSpectrumData spec {};
        if (m_audio) {
            m_audio->GetSpectrum(spec);
            if (m_scene->shaderValueUpdater) {
                auto* wpUpdater =
                    dynamic_cast<wallpaper::WPShaderValueUpdater*>(m_scene->shaderValueUpdater.get());
                if (wpUpdater) {
                    wpUpdater->SetAudioSpectrum(spec.left64,
                                                spec.right64,
                                                spec.left32,
                                                spec.right32,
                                                spec.left16,
                                                spec.right16);
                }
            }
        }

        if (m_scripts && m_scripts->ActiveScriptCount() > 0) {
            m_scripts->Update(deltaSec, m_scene->elapsingTime, spec, *m_scene);
        }

        // Advance any embedded MP4 video textures inside the Scene wallpaper
        for (auto& vt : m_sceneVideoTextures) {
            if (vt.player && vt.player->IsOpen()) {
                vt.dirty = false;
                vt.player->RenderFrame(deltaSec);
                if (vt.dirty && ! vt.lastRgba.empty()) {
                    m_render->updateTexture(vt.texKey, vt.lastRgba.data(), vt.width, vt.height);
                }
            }
        }

        m_scene->shaderValueUpdater->FrameBegin();
        m_scene->shaderValueUpdater->MouseInput(0.5f, 0.5f);
        m_scene->paritileSys->Emitt();

        m_render->drawFrame(*m_scene);

        m_scene->PassFrameTime(deltaSec);
        m_scene->shaderValueUpdater->FrameEnd();
        return true;
    } catch (const std::exception& ex) {
        LOG_ERROR("RenderFrame exception: %s", ex.what());
        return false;
    }
}

void RendererEngine::Shutdown() {
    m_loaded  = false;
    m_isVideo = false;
    m_isWeb   = false;
    wallpaper::WPTexImageParser::SetVideoTexDecodeCallback({});
    ClearSceneVideoTextures();
    if (m_web) {
        m_web->Close();
    }
    if (m_scripts) {
        m_scripts->Reset();
    }
    if (m_text) {
        m_text->Clear();
    }
    if (m_audio) {
        m_audio->Stop();
    }
    if (m_video) {
        m_video->Close();
    }
    if (m_render && m_render->inited()) {
        m_render->clearLastRenderGraph();
    }
    m_rg.reset();
    m_scene.reset();
    if (m_render && m_render->inited()) {
        m_render->destroy();
    }
}

} // namespace lcdfusion_wpe

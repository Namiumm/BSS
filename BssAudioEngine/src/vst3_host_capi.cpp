// Standalone C-ABI wrapper around bss::Vst3PluginInstance for BssVstHost.dll.
// Allows pure-C11 / Blood / FFI consumers to host VST3 plugins without linking C++.

#include "vst3_host.h"

#include <cstdint>
#include <cstring>
#include <string>

#define BSS_VST_EXPORT extern "C" __declspec(dllexport)

BSS_VST_EXPORT void* bss_vst_create(void) {
    try {
        return new bss::Vst3PluginInstance();
    } catch (...) {
        return nullptr;
    }
}

BSS_VST_EXPORT void bss_vst_destroy(void* inst) {
    if (!inst) return;
    try {
        auto* p = static_cast<bss::Vst3PluginInstance*>(inst);
        p->unload();
        delete p;
    } catch (...) {
    }
}

BSS_VST_EXPORT int32_t bss_vst_load(
    void* inst,
    const wchar_t* path,
    const char* class_id_hex,
    double sample_rate,
    int32_t max_block_size
) {
    if (!inst || !path || !path[0]) return 0;
    try {
        auto* p = static_cast<bss::Vst3PluginInstance*>(inst);
        std::wstring wpath(path);
        std::string cid = (class_id_hex && class_id_hex[0]) ? std::string(class_id_hex) : std::string();
        return p->load(wpath, cid, sample_rate, max_block_size) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

BSS_VST_EXPORT void bss_vst_unload(void* inst) {
    if (!inst) return;
    try {
        static_cast<bss::Vst3PluginInstance*>(inst)->unload();
    } catch (...) {
    }
}

BSS_VST_EXPORT void bss_vst_set_bypass(void* inst, int32_t bypassed) {
    if (!inst) return;
    try {
        static_cast<bss::Vst3PluginInstance*>(inst)->setBypass(bypassed != 0);
    } catch (...) {
    }
}

BSS_VST_EXPORT int32_t bss_vst_is_bypassed(void* inst) {
    if (!inst) return 0;
    try {
        return static_cast<bss::Vst3PluginInstance*>(inst)->isBypassed() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

BSS_VST_EXPORT int32_t bss_vst_is_loaded(void* inst) {
    if (!inst) return 0;
    try {
        return static_cast<bss::Vst3PluginInstance*>(inst)->isLoaded() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

BSS_VST_EXPORT void bss_vst_process_stereo(void* inst, float* interleaved_stereo, int32_t frames) {
    if (!inst || !interleaved_stereo || frames <= 0) return;
    try {
        static_cast<bss::Vst3PluginInstance*>(inst)->processInterleavedStereo(interleaved_stereo, frames);
    } catch (...) {
    }
}

BSS_VST_EXPORT int32_t bss_vst_open_editor(void* inst, const wchar_t* title) {
    if (!inst) return 0;
    try {
        std::wstring wtitle = (title && title[0]) ? std::wstring(title) : std::wstring(L"VST3 Plugin");
        return static_cast<bss::Vst3PluginInstance*>(inst)->openEditor(wtitle) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

BSS_VST_EXPORT void bss_vst_close_editor(void* inst) {
    if (!inst) return;
    try {
        static_cast<bss::Vst3PluginInstance*>(inst)->closeEditor();
    } catch (...) {
    }
}

BSS_VST_EXPORT int32_t bss_vst_get_state(void* inst, char* out_b64, int32_t max_len) {
    if (!inst || !out_b64 || max_len <= 0) return 0;
    out_b64[0] = '\0';
    try {
        std::string b64 = static_cast<bss::Vst3PluginInstance*>(inst)->getStateBase64();
        if (b64.empty()) return 0;
        int32_t limit = max_len - 1;
        int32_t copy_len = (b64.size() > static_cast<size_t>(limit))
            ? limit
            : static_cast<int32_t>(b64.size());
        if (copy_len > 0) {
            std::memcpy(out_b64, b64.data(), static_cast<size_t>(copy_len));
        }
        out_b64[copy_len] = '\0';
        return copy_len;
    } catch (...) {
        out_b64[0] = '\0';
        return 0;
    }
}

BSS_VST_EXPORT int32_t bss_vst_set_state(void* inst, const char* b64) {
    if (!inst || !b64 || !b64[0]) return 0;
    try {
        return static_cast<bss::Vst3PluginInstance*>(inst)->setStateBase64(std::string(b64)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

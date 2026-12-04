#include "ue3.h"
#include "log.h"
#include <windows.h>
#include <MinHook.h>
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <string>

namespace dod3 {

namespace {

template <typename T>
struct TArray {
    T* Data;
    int32_t Count;
    int32_t Max;
};

struct FName {
    int32_t Index;
    int32_t Number;
};

constexpr uint64_t kRF_ClassDefaultObject = 0x0000000200000000ULL;
constexpr size_t kUObjFlags = 0x10;
constexpr size_t kUObjInternalIndex = 0x38;
constexpr size_t kUObjOuter = 0x40;
constexpr size_t kUObjName = 0x48;
constexpr size_t kUObjClass = 0x50;
constexpr size_t kUFieldNext = 0x60;

// Dynamically discovered globals & reflection offsets
TArray<void*>* g_names = nullptr;
TArray<void*>* g_objects = nullptr;
void** g_world_ptr = nullptr;
void* g_process_event_addr = nullptr;
void* g_is_draw_hud_addr = nullptr;
void* g_world_tick_addr = nullptr;
void* g_calc_scene_view_addr = nullptr;
void* g_exec_set_force_pause_audio_addr = nullptr;

using FnSetForcePauseAudio = void(__fastcall*)(void* unused_this, int32_t b_pause);
FnSetForcePauseAudio g_set_force_pause_audio = nullptr;

int g_fname_str_offset = -1;
int g_struct_super_offset = -1;
int g_struct_children_offset = -1;
int g_prop_offset_offset = -1;
int g_bool_bitmask_offset = -1;

// Reflected property offsets
int g_wi_players_only_off = -1;
uint32_t g_wi_players_only_mask = 0;
int g_wi_players_only_pending_off = -1;
uint32_t g_wi_players_only_pending_mask = 0;
int g_wi_pauser_off = -1;
int g_actor_location_off = -1;
int g_actor_custom_time_dilation_off = -1;
int g_actor_world_info_off = -1;

void* g_cls_world_info = nullptr;
void* g_cached_world_info = nullptr;
void* g_cached_world_info_cls = nullptr;

// FTViewTarget / FCameraCacheEntry / Camera / PlayerController layout (verified via reflection)
int g_vt_target_off = 0x00;
int g_vt_pov_off = 0x10;
int g_cam_cache_off = -1;       // ACamera::CameraCache (FCameraCacheEntry)
int g_cam_cache_pov_off = 0x04; // FCameraCacheEntry::POV (float TimeStamp + FTPOV POV)
int g_cam_vt_off = -1;          // ACamera::ViewTarget (FTViewTarget)
int g_pc_camera_off = -1;       // APlayerController::PlayerCamera (ACamera*)
int g_pc_pri_off = -1;          // AController::PlayerReplicationInfo (APlayerReplicationInfo*)
int g_pc_my_hud_off = -1;       // APlayerController::myHUD (AHUD*)
int g_hud_show_hud_off = -1;    // AHUD::bShowHUD
uint32_t g_hud_show_hud_mask = 0;
int g_player_actor_off = 0x68;  // UPlayer::Actor (APlayerController*, verified via reflection)

bool g_seen_update_camera = false;
bool g_logged_camera_hook = false;

int32_t g_fname_update_camera = -1;
int32_t g_fname_player_tick = -1;
int32_t g_fname_get_fov_angle = -1;
int32_t g_fname_get_player_view_point = -1;
int32_t g_fname_post_render = -1;
ULONGLONG g_next_reflect_try_ms = 0;
int g_reflect_attempts = 0;

std::atomic<bool> g_reflection_ready{ false };
std::atomic<bool> g_reflection_failed{ false };
std::atomic<bool> g_world_frozen{ false };
std::atomic<bool> g_mod_set_pauser{ false };
bool g_mod_paused_audio = false;
void* g_paused_world_info = nullptr;
void* g_last_pc = nullptr;
void* g_last_hud = nullptr;

PovCallback g_pov_cb = nullptr;
HudHiddenCallback g_hud_cb = nullptr;

// Scoped render-path camera override state (game thread only, active inside CalcSceneView)
bool g_in_calc_scene_view = false;
bool g_csv_override_active = false;
FreeCamPov g_csv_override_pov{};
bool g_has_last_game_pov = false;
FreeCamPov g_last_game_pov{};

// Saved pawn CustomTimeDilation while frozen (kept for selective freeze / fallback)
void* g_frozen_pawn = nullptr;
float g_saved_pawn_dilation = 1.0f;
bool g_has_saved_dilation = false;
void* g_frozen_world_info = nullptr;

// Saved AHUD::bShowHUD state while hidden via F7
void* g_hidden_hud = nullptr;
bool g_saved_show_hud = true;

// Original hooked functions
using FnProcessEvent = void(__fastcall*)(void* obj, void* func, void* parms, void* result);
using FnNativeExec = void(__fastcall*)(void* obj, void* stack, void* result);
using FnWorldTick = void(__fastcall*)(void* world, int32_t tick_type, float delta_seconds);
using FnCalcSceneView = void*(__fastcall*)(void* local_player, void* view_family, float* out_view_loc,
                                           int32_t* out_view_rot, void* viewport, void* view_drawer);

FnProcessEvent g_orig_process_event = nullptr;
FnNativeExec g_orig_is_draw_hud = nullptr;
FnWorldTick g_orig_world_tick = nullptr;
FnCalcSceneView g_orig_calc_scene_view = nullptr;

// PE section info
struct SectionView {
    const uint8_t* start = nullptr;
    size_t size = 0;
};

SectionView g_sec_text{};
SectionView g_sec_rdata{};
SectionView g_sec_data{};

bool init_pe_sections()
{
    HMODULE mod = GetModuleHandleW(nullptr);
    if (!mod) return false;
    auto* base = reinterpret_cast<const uint8_t*>(mod);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        char name[9] = {};
        memcpy(name, sec->Name, 8);
        SectionView v{ base + sec->VirtualAddress, sec->Misc.VirtualSize };
        if (strcmp(name, ".text") == 0) g_sec_text = v;
        else if (strcmp(name, ".rdata") == 0) g_sec_rdata = v;
        else if (strcmp(name, ".data") == 0) g_sec_data = v;
    }
    return g_sec_text.start && g_sec_rdata.start && g_sec_data.start;
}

const uint8_t* find_bytes(const SectionView& sec, const void* needle, size_t len)
{
    if (!sec.start || sec.size < len || len == 0) return nullptr;
    const auto* n = reinterpret_cast<const uint8_t*>(needle);
    const size_t limit = sec.size - len;
    for (size_t i = 0; i <= limit; i++) {
        if (sec.start[i] == n[0] && memcmp(sec.start + i, n, len) == 0) {
            return sec.start + i;
        }
    }
    return nullptr;
}

const uint8_t* find_lea_xref(const uint8_t* target)
{
    if (!target || !g_sec_text.start || g_sec_text.size < 7) return nullptr;
    const uint8_t* p = g_sec_text.start;
    const size_t limit = g_sec_text.size - 7;
    for (size_t i = 0; i <= limit; i++) {
        const uint8_t b0 = p[i];
        if ((b0 == 0x48 || b0 == 0x4C) && p[i + 1] == 0x8D && (p[i + 2] & 0xC7) == 0x05) {
            int32_t disp = 0;
            memcpy(&disp, p + i + 3, 4);
            if (p + i + 7 + disp == target) {
                return p + i;
            }
        }
    }
    return nullptr;
}

bool in_data_section(const uint8_t* addr)
{
    return addr >= g_sec_data.start && addr < g_sec_data.start + g_sec_data.size;
}

const uint8_t* find_rip_data_before(const uint8_t* xref, size_t max_back, bool want_rex, uint8_t opcode)
{
    if (!xref || xref < g_sec_text.start + 8) return nullptr;
    const uint8_t* lo = (xref - g_sec_text.start > max_back) ? (xref - max_back) : g_sec_text.start;
    const size_t insn_len = want_rex ? 7 : 6;
    for (const uint8_t* cur = xref - insn_len; cur >= lo; cur--) {
        if (want_rex) {
            if ((cur[0] == 0x48 || cur[0] == 0x4C) && cur[1] == opcode && (cur[2] & 0xC7) == 0x05) {
                int32_t disp = 0;
                memcpy(&disp, cur + 3, 4);
                const uint8_t* tgt = cur + 7 + disp;
                if (in_data_section(tgt)) return tgt;
            }
        } else {
            if (cur[0] == opcode && (cur[1] & 0xC7) == 0x05) {
                int32_t disp = 0;
                memcpy(&disp, cur + 2, 4);
                const uint8_t* tgt = cur + 6 + disp;
                if (in_data_section(tgt)) return tgt;
            }
        }
    }
    return nullptr;
}

void* find_native_exec(const char* name)
{
    const uint8_t* str_addr = find_bytes(g_sec_rdata, name, strlen(name) + 1);
    if (!str_addr) return nullptr;
    const uint64_t va = reinterpret_cast<uint64_t>(str_addr);
    const uint8_t* entry = find_bytes(g_sec_data, &va, sizeof(va));
    if (!entry) return nullptr;
    void* fn = nullptr;
    memcpy(&fn, entry + 8, sizeof(fn));
    return fn;
}

void* find_function_by_wide_string(const wchar_t* needle)
{
    const uint8_t* str_addr = find_bytes(g_sec_rdata, needle, wcslen(needle) * sizeof(wchar_t));
    if (!str_addr) return nullptr;
    const uint8_t* xref = find_lea_xref(str_addr);
    if (!xref) return nullptr;
    DWORD64 img_base = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(xref), &img_base, nullptr);
    if (!rf) return nullptr;
    return reinterpret_cast<void*>(img_base + rf->BeginAddress);
}

void* find_process_event()
{
    const wchar_t* needle = L"Infinite script recursion";
    const uint8_t* str_addr = find_bytes(g_sec_rdata, needle, wcslen(needle) * sizeof(wchar_t));
    if (!str_addr) {
        log_printf("[ue3] Failed to find 'Infinite script recursion' string");
        return nullptr;
    }
    const uint8_t* xref = find_lea_xref(str_addr);
    if (!xref) {
        log_printf("[ue3] Failed to find XREF to 'Infinite script recursion'");
        return nullptr;
    }
    DWORD64 img_base = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(xref), &img_base, nullptr);
    if (!rf) {
        log_printf("[ue3] RtlLookupFunctionEntry failed for ProcessInternal");
        return nullptr;
    }
    const uint8_t* after = reinterpret_cast<const uint8_t*>(img_base + rf->EndAddress);
    // Skip 0xCC / 0x90 alignment padding to reach the next function (UObject::ProcessEvent)
    const uint8_t* cur = after;
    const uint8_t* limit = after + 0x40;
    while (cur < limit && (*cur == 0xCC || *cur == 0x90)) cur++;
    PRUNTIME_FUNCTION rf_pe = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(cur), &img_base, nullptr);
    if (!rf_pe || reinterpret_cast<const uint8_t*>(img_base + rf_pe->BeginAddress) != cur) {
        log_printf("[ue3] Next function after ProcessInternal not found at %p", cur);
        return nullptr;
    }
    // Verify it checks RF_ClassDefaultObject (mov rax, 0x200000000)
    const uint8_t sig[] = { 0x48, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00 };
    const size_t fn_size = rf_pe->EndAddress - rf_pe->BeginAddress;
    const size_t check_len = fn_size < 0x100 ? fn_size : 0x100;
    for (size_t i = 0; i + sizeof(sig) <= check_len; i++) {
        if (memcmp(cur + i, sig, sizeof(sig)) == 0) {
            return const_cast<uint8_t*>(cur);
        }
    }
    log_printf("[ue3] Candidate ProcessEvent at %p missing RF_ClassDefaultObject check", cur);
    return nullptr;
}

bool locate_engine_globals()
{
    if (!init_pe_sections()) {
        log_printf("[ue3] Failed to parse PE sections");
        return false;
    }

    // 1. FName::Names
    {
        const char* s = "Index < Names.Num()";
        const uint8_t* s_addr = find_bytes(g_sec_rdata, s, strlen(s) + 1);
        const uint8_t* xref = find_lea_xref(s_addr);
        const uint8_t* num_addr = find_rip_data_before(xref, 0x50, false, 0x8B);
        if (num_addr) {
            g_names = reinterpret_cast<TArray<void*>*>(const_cast<uint8_t*>(num_addr - 8));
            log_printf("[ue3] FName::Names = %p (RVA 0x%llX)", g_names,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_names) -
                                            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
        } else {
            log_printf("[ue3] Failed to locate FName::Names");
            return false;
        }
    }

    // 2. GObjObjects
    {
        const char* s = "GObjObjects(InIndex)==NULL";
        const uint8_t* s_addr = find_bytes(g_sec_rdata, s, strlen(s) + 1);
        const uint8_t* xref = find_lea_xref(s_addr);
        const uint8_t* data_addr = find_rip_data_before(xref, 0x50, true, 0x8B);
        if (data_addr) {
            g_objects = reinterpret_cast<TArray<void*>*>(const_cast<uint8_t*>(data_addr));
            log_printf("[ue3] GObjObjects  = %p (RVA 0x%llX)", g_objects,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_objects) -
                                            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
        } else {
            log_printf("[ue3] Failed to locate GObjObjects");
            return false;
        }
    }

    // 3. GWorld
    {
        const char* s = "GWorld == this || GIsCooking";
        const uint8_t* s_addr = find_bytes(g_sec_rdata, s, strlen(s) + 1);
        const uint8_t* xref = find_lea_xref(s_addr);
        const uint8_t* gw_addr = find_rip_data_before(xref, 0x60, true, 0x39);
        if (!gw_addr) gw_addr = find_rip_data_before(xref, 0x60, true, 0x3B);
        if (gw_addr) {
            g_world_ptr = reinterpret_cast<void**>(const_cast<uint8_t*>(gw_addr));
            log_printf("[ue3] GWorld       = %p (RVA 0x%llX)", g_world_ptr,
                       (unsigned long long)(reinterpret_cast<uintptr_t>(g_world_ptr) -
                                            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
        } else {
            log_printf("[ue3] Warning: Failed to locate GWorld (will fallback to GObjObjects)");
        }
    }

    // 4. UObject::ProcessEvent
    g_process_event_addr = find_process_event();
    if (!g_process_event_addr) {
        log_printf("[ue3] Failed to locate UObject::ProcessEvent");
        return false;
    }
    log_printf("[ue3] ProcessEvent = %p (RVA 0x%llX)", g_process_event_addr,
               (unsigned long long)(reinterpret_cast<uintptr_t>(g_process_event_addr) -
                                    reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));

    // 5. ASqex03GameHUDexecIsDrawHUD (for F7 Hide HUD)
    g_is_draw_hud_addr = find_native_exec("ASqex03GameHUDexecIsDrawHUD");
    if (g_is_draw_hud_addr) {
        log_printf("[ue3] IsDrawHUD    = %p (RVA 0x%llX)", g_is_draw_hud_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_is_draw_hud_addr) -
                                        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    } else {
        log_printf("[ue3] Warning: Failed to locate ASqex03GameHUDexecIsDrawHUD");
    }

    // 6. UWorld::Tick (for full World Freeze)
    g_world_tick_addr = find_function_by_wide_string(L"Verifying SkeleltalMesh : DONE");
    if (g_world_tick_addr) {
        log_printf("[ue3] UWorld::Tick = %p (RVA 0x%llX)", g_world_tick_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_world_tick_addr) -
                                        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    } else {
        log_printf("[ue3] Warning: Failed to locate UWorld::Tick (will fallback to bPlayersOnly)");
    }

    // 7. ULocalPlayer::CalcSceneView (render-path camera override)
    g_calc_scene_view_addr = find_function_by_wide_string(L"RimLightColor");
    if (g_calc_scene_view_addr) {
        log_printf("[ue3] CalcSceneView= %p (RVA 0x%llX)", g_calc_scene_view_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_calc_scene_view_addr) -
                                        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    } else {
        log_printf("[ue3] Warning: Failed to locate ULocalPlayer::CalcSceneView (will fallback to ProcessEvent)");
    }

    // 8. USqex03GameBGMManagerexecSetForcePauseAudio (for pausing audio/rhythm in sync during World Freeze)
    g_exec_set_force_pause_audio_addr = find_native_exec("USqex03GameBGMManagerexecSetForcePauseAudio");
    if (g_exec_set_force_pause_audio_addr) {
        log_printf("[ue3] ForcePauseAud= %p (RVA 0x%llX)", g_exec_set_force_pause_audio_addr,
                   (unsigned long long)(reinterpret_cast<uintptr_t>(g_exec_set_force_pause_audio_addr) -
                                        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    } else {
        log_printf("[ue3] Warning: Failed to locate USqex03GameBGMManagerexecSetForcePauseAudio");
    }

    return true;
}

bool ptr_plausible(const void* p)
{
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x10000ULL && v < 0x00007FFFFFFFFFFFULL && (v & 3ULL) == 0;
}

bool ptr_plausible_unaligned(const void* p)
{
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x10000ULL && v < 0x00007FFFFFFFFFFFULL;
}

bool detect_fname_offset()
{
    if (g_fname_str_offset >= 0) return true;
    if (!g_names || !ptr_plausible(g_names->Data) || g_names->Count <= 0) return false;
    void* entry0 = g_names->Data[0];
    if (!ptr_plausible_unaligned(entry0)) return false;
    const auto* b = reinterpret_cast<const uint8_t*>(entry0);
    const int candidates[] = { 0x14, 0x18, 0x10, 0x1C, 0x20 };
    for (int off : candidates) {
        if (memcmp(b + off, "None", 5) == 0) {
            g_fname_str_offset = off;
            log_printf("[ue3] FNameEntry string offset = +0x%X (ANSI)", off);
            return true;
        }
        if (memcmp(b + off, L"None", 10) == 0) {
            g_fname_str_offset = off;
            log_printf("[ue3] FNameEntry string offset = +0x%X (UTF16)", off);
            return true;
        }
    }
    return false;
}

bool read_fname(const FName& fn, char* out, size_t out_sz)
{
    if (!out || out_sz < 2) return false;
    out[0] = '\0';
    if (!detect_fname_offset()) return false;
    if (fn.Index < 0 || fn.Index >= g_names->Count) return false;
    void* entry = g_names->Data[fn.Index];
    if (!ptr_plausible_unaligned(entry)) return false;

    const auto* b = reinterpret_cast<const uint8_t*>(entry);
    int32_t idx_flags = 0;
    memcpy(&idx_flags, b + 8, 4);
    const bool is_wide = (idx_flags & 1) != 0;
    size_t len = 0;
    if (is_wide) {
        const auto* ws = reinterpret_cast<const wchar_t*>(b + g_fname_str_offset);
        while (len + 1 < out_sz && ws[len] != 0) {
            out[len] = (ws[len] >= 0x20 && ws[len] < 0x7F) ? (char)ws[len] : '?';
            len++;
        }
    } else {
        const auto* as = reinterpret_cast<const char*>(b + g_fname_str_offset);
        while (len + 1 < out_sz && as[len] != 0) {
            out[len] = as[len];
            len++;
        }
    }
    out[len] = '\0';
    return len > 0;
}

bool get_obj_name(const void* obj, char* out, size_t out_sz)
{
    if (!ptr_plausible(obj)) {
        if (out && out_sz) out[0] = '\0';
        return false;
    }
    FName fn{};
    memcpy(&fn, reinterpret_cast<const uint8_t*>(obj) + kUObjName, sizeof(fn));
    return read_fname(fn, out, out_sz);
}

void* get_obj_class(const void* obj)
{
    if (!ptr_plausible(obj)) return nullptr;
    void* cls = nullptr;
    memcpy(&cls, reinterpret_cast<const uint8_t*>(obj) + kUObjClass, sizeof(cls));
    return cls;
}

void* get_obj_outer(const void* obj)
{
    if (!ptr_plausible(obj)) return nullptr;
    void* outer = nullptr;
    memcpy(&outer, reinterpret_cast<const uint8_t*>(obj) + kUObjOuter, sizeof(outer));
    return outer;
}

uint64_t get_obj_flags(const void* obj)
{
    if (!ptr_plausible(obj)) return 0;
    uint64_t f = 0;
    memcpy(&f, reinterpret_cast<const uint8_t*>(obj) + kUObjFlags, sizeof(f));
    return f;
}

void* find_class_by_name(const char* name)
{
    if (!g_objects || !ptr_plausible(g_objects->Data)) return nullptr;
    char buf[128];
    char cls_buf[64];
    for (int32_t i = 0; i < g_objects->Count; i++) {
        void* obj = g_objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (!get_obj_name(obj, buf, sizeof(buf))) continue;
        if (strcmp(buf, name) != 0) continue;
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, cls_buf, sizeof(cls_buf)) && strcmp(cls_buf, "Class") == 0) {
            return obj;
        }
    }
    return nullptr;
}

void* find_struct_by_name(const char* name)
{
    if (!g_objects || !ptr_plausible(g_objects->Data)) return nullptr;
    char buf[128];
    char cls_buf[64];
    for (int32_t i = 0; i < g_objects->Count; i++) {
        void* obj = g_objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (!get_obj_name(obj, buf, sizeof(buf))) continue;
        if (strcmp(buf, name) != 0) continue;
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, cls_buf, sizeof(cls_buf)) &&
            (strcmp(cls_buf, "ScriptStruct") == 0 || strcmp(cls_buf, "Class") == 0)) {
            return obj;
        }
    }
    return nullptr;
}

void* find_property_in_struct(void* ustruct, const char* prop_name)
{
    if (!ptr_plausible(ustruct) || g_struct_children_offset < 0) return nullptr;
    char buf[128];
    void* cur_struct = ustruct;
    int depth = 0;
    while (ptr_plausible(cur_struct) && depth++ < 32) {
        void* child = nullptr;
        memcpy(&child, reinterpret_cast<const uint8_t*>(cur_struct) + g_struct_children_offset, sizeof(child));
        int guard = 0;
        while (ptr_plausible(child) && guard++ < 4096) {
            if (get_obj_name(child, buf, sizeof(buf)) && strcmp(buf, prop_name) == 0) {
                return child;
            }
            void* next = nullptr;
            memcpy(&next, reinterpret_cast<const uint8_t*>(child) + kUFieldNext, sizeof(next));
            child = next;
        }
        if (g_struct_super_offset < 0) break;
        void* super = nullptr;
        memcpy(&super, reinterpret_cast<const uint8_t*>(cur_struct) + g_struct_super_offset, sizeof(super));
        cur_struct = super;
    }
    return nullptr;
}

int get_prop_offset(void* prop)
{
    if (!ptr_plausible(prop) || g_prop_offset_offset < 0) return -1;
    int32_t off = -1;
    memcpy(&off, reinterpret_cast<const uint8_t*>(prop) + g_prop_offset_offset, sizeof(off));
    return off;
}

uint32_t get_bool_bitmask(void* prop)
{
    if (!ptr_plausible(prop) || g_bool_bitmask_offset < 0) return 0;
    uint32_t m = 0;
    memcpy(&m, reinterpret_cast<const uint8_t*>(prop) + g_bool_bitmask_offset, sizeof(m));
    return m;
}

int32_t find_fname_index(const char* target)
{
    if (!g_names || !ptr_plausible(g_names->Data) || !detect_fname_offset()) return -1;
    char buf[128];
    for (int32_t i = 0; i < g_names->Count; i++) {
        FName fn{ i, 0 };
        if (read_fname(fn, buf, sizeof(buf)) && strcmp(buf, target) == 0) {
            return i;
        }
    }
    return -1;
}

void run_reflection_discovery_impl()
{
    if (!g_objects || !g_names || g_objects->Count < 2000 || g_names->Count < 2000) return;
    if (g_world_ptr && !ptr_plausible(*g_world_ptr)) return;
    if (!detect_fname_offset()) return;

    void* cls_object = find_class_by_name("Object");
    void* cls_actor = find_class_by_name("Actor");
    void* cls_world_info = find_class_by_name("WorldInfo");
    if (!cls_object || !cls_actor || !cls_world_info) {
        log_printf("[ue3] Waiting for core classes (objects=%d names=%d obj=%p actor=%p wi=%p)",
                   g_objects->Count, g_names->Count, cls_object, cls_actor, cls_world_info);
        return;
    }
    g_cls_world_info = cls_world_info;

    // 1. Discover UStruct::SuperField by locating cls_object inside cls_actor
    for (int off = 0x60; off <= 0xC0; off += 4) {
        void* p = nullptr;
        memcpy(&p, reinterpret_cast<const uint8_t*>(cls_actor) + off, sizeof(p));
        if (p == cls_object) {
            g_struct_super_offset = off;
            break;
        }
    }
    if (g_struct_super_offset < 0) {
        log_printf("[ue3] Failed to discover UStruct::SuperField");
        g_reflection_failed.store(true);
        return;
    }

    // 2. Discover UStruct::Children (immediately after SuperField, pointing to a UField whose Outer == cls_actor)
    for (int off = g_struct_super_offset + 8; off <= g_struct_super_offset + 0x28; off += 4) {
        void* p = nullptr;
        memcpy(&p, reinterpret_cast<const uint8_t*>(cls_actor) + off, sizeof(p));
        if (ptr_plausible(p) && get_obj_outer(p) == cls_actor) {
            g_struct_children_offset = off;
            break;
        }
    }
    if (g_struct_children_offset < 0) {
        log_printf("[ue3] Failed to discover UStruct::Children");
        g_reflection_failed.store(true);
        return;
    }

    // 3. Discover UProperty::Offset using Object's known properties: Outer=0x40, Name=0x48, Class=0x50
    void* prop_outer = find_property_in_struct(cls_object, "Outer");
    void* prop_name = find_property_in_struct(cls_object, "Name");
    void* prop_class = find_property_in_struct(cls_object, "Class");
    if (prop_outer && prop_name && prop_class) {
        for (int off = 0x60; off <= 0xC0; off += 4) {
            int32_t o1 = 0, o2 = 0, o3 = 0;
            memcpy(&o1, reinterpret_cast<const uint8_t*>(prop_outer) + off, 4);
            memcpy(&o2, reinterpret_cast<const uint8_t*>(prop_name) + off, 4);
            memcpy(&o3, reinterpret_cast<const uint8_t*>(prop_class) + off, 4);
            if (o1 == (int32_t)kUObjOuter && o2 == (int32_t)kUObjName && o3 == (int32_t)kUObjClass) {
                g_prop_offset_offset = off;
                break;
            }
        }
    }
    if (g_prop_offset_offset < 0) {
        log_printf("[ue3] Failed to discover UProperty::Offset");
        g_reflection_failed.store(true);
        return;
    }

    // 4. Discover UBoolProperty::BitMask using WorldInfo::bPlayersOnly & bPlayersOnlyPending
    void* prop_po = find_property_in_struct(cls_world_info, "bPlayersOnly");
    void* prop_pop = find_property_in_struct(cls_world_info, "bPlayersOnlyPending");
    if (prop_po && prop_pop) {
        for (int off = g_prop_offset_offset + 4; off <= 0xE0; off += 4) {
            uint32_t m1 = 0, m2 = 0;
            memcpy(&m1, reinterpret_cast<const uint8_t*>(prop_po) + off, 4);
            memcpy(&m2, reinterpret_cast<const uint8_t*>(prop_pop) + off, 4);
            const bool p1 = m1 != 0 && (m1 & (m1 - 1)) == 0;
            const bool p2 = m2 != 0 && (m2 & (m2 - 1)) == 0;
            if (p1 && p2 && m1 != m2) {
                g_bool_bitmask_offset = off;
                break;
            }
        }
    }

    // 5. Cache key gameplay / camera / world properties
    if (prop_po) {
        g_wi_players_only_off = get_prop_offset(prop_po);
        g_wi_players_only_mask = get_bool_bitmask(prop_po);
    }
    if (prop_pop) {
        g_wi_players_only_pending_off = get_prop_offset(prop_pop);
        g_wi_players_only_pending_mask = get_bool_bitmask(prop_pop);
    }
    if (void* p = find_property_in_struct(cls_world_info, "Pauser")) {
        g_wi_pauser_off = get_prop_offset(p);
    }
    if (void* p = find_property_in_struct(cls_actor, "Location")) {
        g_actor_location_off = get_prop_offset(p);
    }
    if (void* p = find_property_in_struct(cls_actor, "CustomTimeDilation")) {
        g_actor_custom_time_dilation_off = get_prop_offset(p);
    }
    if (void* p = find_property_in_struct(cls_actor, "WorldInfo")) {
        g_actor_world_info_off = get_prop_offset(p);
    }

    // Verify FTViewTarget, FCameraCacheEntry, Camera, and PlayerController layouts via reflection
    if (void* st_vt = find_struct_by_name("TViewTarget")) {
        if (void* p_t = find_property_in_struct(st_vt, "Target")) g_vt_target_off = get_prop_offset(p_t);
        if (void* p_p = find_property_in_struct(st_vt, "POV")) g_vt_pov_off = get_prop_offset(p_p);
    }
    if (void* st_cc = find_struct_by_name("TCameraCacheEntry")) {
        if (void* p_p = find_property_in_struct(st_cc, "POV")) g_cam_cache_pov_off = get_prop_offset(p_p);
    }
    if (void* cls_cam = find_class_by_name("Camera")) {
        if (void* p = find_property_in_struct(cls_cam, "CameraCache")) g_cam_cache_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_cam, "ViewTarget")) g_cam_vt_off = get_prop_offset(p);
    }
    if (void* cls_pc = find_class_by_name("PlayerController")) {
        if (void* p = find_property_in_struct(cls_pc, "PlayerCamera")) g_pc_camera_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_pc, "PlayerReplicationInfo")) g_pc_pri_off = get_prop_offset(p);
        if (void* p = find_property_in_struct(cls_pc, "myHUD")) g_pc_my_hud_off = get_prop_offset(p);
    }
    if (void* cls_hud = find_class_by_name("HUD")) {
        if (void* p = find_property_in_struct(cls_hud, "bShowHUD")) {
            g_hud_show_hud_off = get_prop_offset(p);
            g_hud_show_hud_mask = get_bool_bitmask(p);
        }
    }
    if (void* cls_player = find_class_by_name("Player")) {
        if (void* p = find_property_in_struct(cls_player, "Actor")) {
            const int off = get_prop_offset(p);
            if (off > 0) g_player_actor_off = off;
        }
    }

    // Resolve USqex03GameBGMManager::SetForcePauseAudio via exec thunk vtable call (FF 90 <disp32>)
    if (g_exec_set_force_pause_audio_addr && !g_set_force_pause_audio) {
        const auto* code = reinterpret_cast<const uint8_t*>(g_exec_set_force_pause_audio_addr);
        uint32_t vt_off = 0;
        for (size_t i = 0; i + 6 <= 0x100; i++) {
            if (code[i] == 0xFF && code[i + 1] == 0x90) {
                uint32_t disp = 0;
                memcpy(&disp, code + i + 2, 4);
                if (disp >= 0x100 && disp <= 0x1000 && (disp & 7) == 0) {
                    vt_off = disp;
                    break;
                }
            }
        }
        if (vt_off != 0 && g_objects && ptr_plausible(g_objects->Data)) {
            char cls_buf[64];
            for (int32_t i = 0; i < g_objects->Count; i++) {
                void* obj = g_objects->Data[i];
                if (!ptr_plausible(obj)) continue;
                void* cls = get_obj_class(obj);
                if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf))) continue;
                if (strcmp(cls_buf, "Sqex03GameBGMManager") != 0) continue;
                void** vtable = nullptr;
                memcpy(&vtable, obj, sizeof(vtable));
                if (ptr_plausible(vtable)) {
                    void* fn = vtable[vt_off / sizeof(void*)];
                    const auto* fnb = reinterpret_cast<const uint8_t*>(fn);
                    if (g_sec_text.start && fnb >= g_sec_text.start && fnb < g_sec_text.start + g_sec_text.size) {
                        g_set_force_pause_audio = reinterpret_cast<FnSetForcePauseAudio>(fn);
                        log_printf("[ue3] BGMManager::SetForcePauseAudio = %p (vtable+0x%X)", fn, vt_off);
                        break;
                    }
                }
            }
        }
    }

    g_fname_update_camera = find_fname_index("UpdateCamera");
    g_fname_player_tick = find_fname_index("PlayerTick");
    g_fname_get_fov_angle = find_fname_index("GetFOVAngle");
    g_fname_get_player_view_point = find_fname_index("GetPlayerViewPoint");
    g_fname_post_render = find_fname_index("PostRender");

    log_printf("[ue3] Reflection ready: Super=+0x%X Children=+0x%X PropOff=+0x%X BitMask=+0x%X",
               g_struct_super_offset, g_struct_children_offset, g_prop_offset_offset, g_bool_bitmask_offset);
    log_printf("[ue3] WorldInfo: bPlayersOnly=+0x%X (0x%08X), Pending=+0x%X (0x%08X), Pauser=+0x%X",
               g_wi_players_only_off, g_wi_players_only_mask, g_wi_players_only_pending_off,
               g_wi_players_only_pending_mask, g_wi_pauser_off);
    log_printf("[ue3] Actor: Location=+0x%X CustomTimeDilation=+0x%X WorldInfo=+0x%X | PC::PlayerCamera=+0x%X PC::PRI=+0x%X PC::myHUD=+0x%X Player::Actor=+0x%X",
               g_actor_location_off, g_actor_custom_time_dilation_off, g_actor_world_info_off, g_pc_camera_off, g_pc_pri_off, g_pc_my_hud_off, g_player_actor_off);
    log_printf("[ue3] HUD: bShowHUD=+0x%X (0x%08X)", g_hud_show_hud_off, g_hud_show_hud_mask);
    log_printf("[ue3] Camera: CameraCache=+0x%X (POV=+0x%X) ViewTarget=+0x%X (Target=+0x%X POV=+0x%X)",
               g_cam_cache_off, g_cam_cache_pov_off, g_cam_vt_off, g_vt_target_off, g_vt_pov_off);
    log_printf("[ue3] FName indices: UpdateCamera=%d PlayerTick=%d GetFOVAngle=%d GetPlayerViewPoint=%d PostRender=%d",
               g_fname_update_camera, g_fname_player_tick, g_fname_get_fov_angle, g_fname_get_player_view_point,
               g_fname_post_render);

    g_reflection_ready.store(true, std::memory_order_release);
}

void ensure_reflection_ready()
{
    if (g_reflection_ready.load(std::memory_order_acquire) || g_reflection_failed.load(std::memory_order_relaxed))
        return;

    const ULONGLONG now = GetTickCount64();
    if (now < g_next_reflect_try_ms) return;
    g_next_reflect_try_ms = now + 500;
    if (++g_reflect_attempts > 60) {
        log_printf("[ue3] Giving up on reflection discovery after 60 attempts");
        g_reflection_failed.store(true);
        return;
    }

    __try {
        run_reflection_discovery_impl();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log_printf("[ue3] Exception 0x%08X during reflection discovery (attempt %d)", GetExceptionCode(),
                   g_reflect_attempts);
    }
}

bool is_valid_uobject(const void* obj)
{
    if (!ptr_plausible(obj) || !g_objects || !ptr_plausible(g_objects->Data)) return false;
    int32_t idx = -1;
    memcpy(&idx, reinterpret_cast<const uint8_t*>(obj) + kUObjInternalIndex, 4);
    return idx >= 0 && idx < g_objects->Count && g_objects->Data[idx] == obj;
}

void* find_live_world_info()
{
    if (!g_objects || !ptr_plausible(g_objects->Data)) return nullptr;
    void* active_world = (g_world_ptr && ptr_plausible(*g_world_ptr)) ? *g_world_ptr : nullptr;

    auto matches_active_world = [active_world](const void* wi) -> bool {
        if (!active_world) return true;
        void* outer = get_obj_outer(wi);  // PersistentLevel
        return outer && get_obj_outer(outer) == active_world;
    };

    // Fast path 1: cached WorldInfo still live, same class, and belongs to active GWorld
    if (g_cached_world_info && is_valid_uobject(g_cached_world_info) &&
        !(get_obj_flags(g_cached_world_info) & kRF_ClassDefaultObject) &&
        get_obj_class(g_cached_world_info) == g_cached_world_info_cls &&
        matches_active_world(g_cached_world_info)) {
        return g_cached_world_info;
    }

    // Fast path 2: read AActor::WorldInfo directly from the active PlayerController
    if (g_actor_world_info_off >= 0 && is_valid_uobject(g_last_pc)) {
        void* wi = nullptr;
        memcpy(&wi, reinterpret_cast<const uint8_t*>(g_last_pc) + g_actor_world_info_off, sizeof(wi));
        if (is_valid_uobject(wi) && !(get_obj_flags(wi) & kRF_ClassDefaultObject) && matches_active_world(wi)) {
            g_cached_world_info = wi;
            g_cached_world_info_cls = get_obj_class(wi);
            return wi;
        }
    }

    // Fallback: scan GObjObjects once per level transition and cache the result
    char cls_buf[64];
    void* fallback = nullptr;
    for (int32_t i = g_objects->Count - 1; i >= 0; i--) {
        void* obj = g_objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (get_obj_flags(obj) & kRF_ClassDefaultObject) continue;
        void* cls = get_obj_class(obj);
        if (!cls) continue;
        if (g_cls_world_info) {
            if (cls != g_cls_world_info) continue;
        } else {
            if (!get_obj_name(cls, cls_buf, sizeof(cls_buf)) || strcmp(cls_buf, "WorldInfo") != 0) continue;
        }
        if (active_world && matches_active_world(obj)) {
            g_cached_world_info = obj;
            g_cached_world_info_cls = cls;
            return obj;
        }
        if (!fallback) fallback = obj;
    }
    if (fallback) {
        g_cached_world_info = fallback;
        g_cached_world_info_cls = get_obj_class(fallback);
    }
    return fallback;
}

bool is_game_paused()
{
    if (g_mod_set_pauser.load(std::memory_order_relaxed)) return false;
    if (!g_reflection_ready.load(std::memory_order_acquire) || g_wi_pauser_off < 0) return false;
    void* wi = find_live_world_info();
    if (!ptr_plausible(wi)) return false;
    void* pauser = nullptr;
    memcpy(&pauser, reinterpret_cast<const uint8_t*>(wi) + g_wi_pauser_off, sizeof(pauser));
    return pauser != nullptr;
}

void restore_frozen_pawn_dilation()
{
    if (g_has_saved_dilation && ptr_plausible(g_frozen_pawn) && g_actor_custom_time_dilation_off >= 0) {
        // Verify pawn is still valid (not GC'd) by checking its InternalIndex in GObjObjects
        int32_t idx = -1;
        memcpy(&idx, reinterpret_cast<const uint8_t*>(g_frozen_pawn) + kUObjInternalIndex, 4);
        if (g_objects && idx >= 0 && idx < g_objects->Count && g_objects->Data[idx] == g_frozen_pawn) {
            memcpy(reinterpret_cast<uint8_t*>(g_frozen_pawn) + g_actor_custom_time_dilation_off,
                   &g_saved_pawn_dilation, sizeof(float));
        }
    }
    g_frozen_pawn = nullptr;
    g_has_saved_dilation = false;
}

void apply_pawn_dilation_freeze(void* pawn)
{
    if (!ptr_plausible(pawn) || g_actor_custom_time_dilation_off < 0) return;
    if (g_has_saved_dilation && g_frozen_pawn != pawn) {
        restore_frozen_pawn_dilation();
    }
    auto* ptr = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(pawn) + g_actor_custom_time_dilation_off);
    if (!g_has_saved_dilation) {
        g_frozen_pawn = pawn;
        g_saved_pawn_dilation = (*ptr > 0.001f && isfinite(*ptr)) ? *ptr : 1.0f;
        g_has_saved_dilation = true;
    }
    *ptr = 0.0f;
}

bool str_icontains(const char* hay, const char* needle)
{
    if (!hay || !needle || !*needle) return false;
    const size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return true;
    }
    return false;
}

void* find_player_replication_info()
{
    if (g_pc_pri_off >= 0 && is_valid_uobject(g_last_pc)) {
        void* pri = nullptr;
        memcpy(&pri, reinterpret_cast<const uint8_t*>(g_last_pc) + g_pc_pri_off, sizeof(pri));
        if (is_valid_uobject(pri)) return pri;
    }
    if (!g_objects || !ptr_plausible(g_objects->Data)) return nullptr;
    char cls_buf[64];
    for (int32_t i = g_objects->Count - 1; i >= 0; i--) {
        void* obj = g_objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (get_obj_flags(obj) & kRF_ClassDefaultObject) continue;
        void* cls = get_obj_class(obj);
        if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf))) continue;
        if (str_icontains(cls_buf, "PlayerReplicationInfo")) return obj;
    }
    return nullptr;
}

void call_set_force_pause_audio(bool pause)
{
    if (!g_set_force_pause_audio) return;
    __try {
        g_set_force_pause_audio(nullptr, pause ? 1 : 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log_printf("[ue3] Exception 0x%08X in SetForcePauseAudio(%d)", GetExceptionCode(), pause ? 1 : 0);
    }
}

void set_headless_pause(bool on)
{
    if (on) {
        if (g_reflection_ready.load(std::memory_order_acquire) && g_wi_pauser_off >= 0 &&
            !g_mod_set_pauser.load(std::memory_order_relaxed)) {
            void* wi = find_live_world_info();
            if (is_valid_uobject(wi)) {
                void* cur_pauser = nullptr;
                memcpy(&cur_pauser, reinterpret_cast<const uint8_t*>(wi) + g_wi_pauser_off, sizeof(cur_pauser));
                if (cur_pauser == nullptr) {
                    void* pri = find_player_replication_info();
                    if (is_valid_uobject(pri)) {
                        memcpy(reinterpret_cast<uint8_t*>(wi) + g_wi_pauser_off, &pri, sizeof(pri));
                        g_paused_world_info = wi;
                        g_mod_set_pauser.store(true, std::memory_order_relaxed);
                    }
                }
            }
        }
        if (!g_mod_paused_audio && g_set_force_pause_audio) {
            call_set_force_pause_audio(true);
            g_mod_paused_audio = true;
        }
    } else {
        if (g_mod_set_pauser.load(std::memory_order_relaxed)) {
            void* wi = find_live_world_info();
            void* target_wi = is_valid_uobject(wi) ? wi : g_paused_world_info;
            if (is_valid_uobject(target_wi) && g_wi_pauser_off >= 0) {
                void* null_pauser = nullptr;
                memcpy(reinterpret_cast<uint8_t*>(target_wi) + g_wi_pauser_off, &null_pauser, sizeof(null_pauser));
            }
            g_paused_world_info = nullptr;
            g_mod_set_pauser.store(false, std::memory_order_relaxed);
        }
        if (g_mod_paused_audio) {
            call_set_force_pause_audio(false);
            g_mod_paused_audio = false;
        }
    }
}

void* find_live_hud()
{
    if (g_pc_my_hud_off >= 0 && is_valid_uobject(g_last_pc)) {
        void* hud = nullptr;
        memcpy(&hud, reinterpret_cast<const uint8_t*>(g_last_pc) + g_pc_my_hud_off, sizeof(hud));
        if (is_valid_uobject(hud)) return hud;
    }
    if (!g_objects || !ptr_plausible(g_objects->Data)) return nullptr;
    char cls_buf[64];
    for (int32_t i = g_objects->Count - 1; i >= 0; i--) {
        void* obj = g_objects->Data[i];
        if (!ptr_plausible(obj)) continue;
        if (get_obj_flags(obj) & kRF_ClassDefaultObject) continue;
        void* cls = get_obj_class(obj);
        if (!cls || !get_obj_name(cls, cls_buf, sizeof(cls_buf))) continue;
        if (strcmp(cls_buf, "Sqex03GameHUD") == 0 || strcmp(cls_buf, "HUD") == 0) return obj;
    }
    return nullptr;
}

void restore_hidden_hud()
{
    if (!g_hidden_hud) return;
    if (g_hud_show_hud_off >= 0 && g_hud_show_hud_mask != 0 && is_valid_uobject(g_hidden_hud)) {
        auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(g_hidden_hud) + g_hud_show_hud_off);
        if (g_saved_show_hud) *flags |= g_hud_show_hud_mask;
        else *flags &= ~g_hud_show_hud_mask;
        log_printf("[ue3] HUD bShowHUD restored to %d (HUD=%p)", g_saved_show_hud ? 1 : 0, g_hidden_hud);
    }
    g_hidden_hud = nullptr;
}

void sync_hud_visibility()
{
    if (!g_reflection_ready.load(std::memory_order_acquire) || g_hud_show_hud_off < 0 || g_hud_show_hud_mask == 0) {
        return;
    }
    const bool want_hide = g_hud_cb && g_hud_cb() && !is_game_paused();
    if (want_hide) {
        void* hud = find_live_hud();
        if (!is_valid_uobject(hud)) return;
        auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(hud) + g_hud_show_hud_off);
        if (g_hidden_hud != hud) {
            restore_hidden_hud();
            g_saved_show_hud = ((*flags & g_hud_show_hud_mask) != 0);
            g_hidden_hud = hud;
            log_printf("[ue3] HUD bShowHUD=0 (HUD=%p, prev=%d)", hud, g_saved_show_hud ? 1 : 0);
        }
        *flags &= ~g_hud_show_hud_mask;
    } else if (g_hidden_hud) {
        restore_hidden_hud();
    }
}

void apply_camera_pov_override(void* camera, const char* source_event)
{
    if (!g_pov_cb || !ptr_plausible(camera) || g_cam_cache_off < 0) return;

    auto* cbytes = reinterpret_cast<uint8_t*>(camera);
    FreeCamPov pov{};
    memcpy(&pov, cbytes + g_cam_cache_off + g_cam_cache_pov_off, sizeof(pov));

    void* target = nullptr;
    if (g_cam_vt_off >= 0) {
        memcpy(&target, cbytes + g_cam_vt_off + g_vt_target_off, sizeof(target));
    }

    bool is_gameplay = false;
    char tgt_cls[64] = "none";
    if (ptr_plausible(target)) {
        void* tcls = get_obj_class(target);
        if (tcls && get_obj_name(tcls, tgt_cls, sizeof(tgt_cls))) {
            is_gameplay = str_icontains(tgt_cls, "Pawn");
        }
    }

    if (!g_logged_camera_hook) {
        g_logged_camera_hook = true;
        char cam_cls[64] = "?";
        if (void* c = get_obj_class(camera)) get_obj_name(c, cam_cls, sizeof(cam_cls));
        log_printf("[ue3] Camera hook active via %s: cam=%s target=%s POV=(%.1f, %.1f, %.1f) FOV=%.1f",
                   source_event, cam_cls, tgt_cls, (double)pov.location[0], (double)pov.location[1],
                   (double)pov.location[2], (double)pov.fov);
    }

    if (g_pov_cb(is_gameplay, is_gameplay ? target : nullptr, &pov)) {
        memcpy(cbytes + g_cam_cache_off + g_cam_cache_pov_off, &pov, sizeof(pov));
        if (g_cam_vt_off >= 0) {
            memcpy(cbytes + g_cam_vt_off + g_vt_pov_off, &pov, sizeof(pov));
        }
    }
    sync_hud_visibility();
}

void __fastcall hook_world_tick(void* world, int32_t tick_type, float delta_seconds)
{
    if (g_world_frozen.load(std::memory_order_relaxed) &&
        (!g_world_ptr || !ptr_plausible(*g_world_ptr) || world == *g_world_ptr)) {
        return;
    }
    g_orig_world_tick(world, tick_type, delta_seconds);
}

void* __fastcall hook_calc_scene_view(void* local_player, void* view_family, float* out_view_loc,
                                      int32_t* out_view_rot, void* viewport, void* view_drawer)
{
    if (!g_pov_cb || !ptr_plausible(local_player)) {
        return g_orig_calc_scene_view(local_player, view_family, out_view_loc, out_view_rot, viewport, view_drawer);
    }

    if (!g_reflection_ready.load(std::memory_order_acquire)) {
        if (!g_reflection_failed.load(std::memory_order_relaxed)) {
            ensure_reflection_ready();
        }
        return g_orig_calc_scene_view(local_player, view_family, out_view_loc, out_view_rot, viewport, view_drawer);
    }

    // Resolve PlayerController -> PlayerCamera -> ViewTarget for is_gameplay / pawn detection
    void* actor = nullptr;
    memcpy(&actor, reinterpret_cast<const uint8_t*>(local_player) + g_player_actor_off, sizeof(actor));
    if (ptr_plausible(actor)) {
        g_last_pc = actor;
        if (g_pc_my_hud_off >= 0) {
            void* hud = nullptr;
            memcpy(&hud, reinterpret_cast<const uint8_t*>(actor) + g_pc_my_hud_off, sizeof(hud));
            if (ptr_plausible(hud)) g_last_hud = hud;
        }
    }

    void* cam = nullptr;
    if (ptr_plausible(actor) && g_pc_camera_off >= 0) {
        memcpy(&cam, reinterpret_cast<const uint8_t*>(actor) + g_pc_camera_off, sizeof(cam));
    }

    void* target = nullptr;
    if (ptr_plausible(cam) && g_cam_vt_off >= 0) {
        memcpy(&target, reinterpret_cast<const uint8_t*>(cam) + g_cam_vt_off + g_vt_target_off, sizeof(target));
    }

    bool is_gameplay = false;
    char tgt_cls[64] = "none";
    if (ptr_plausible(target)) {
        void* tcls = get_obj_class(target);
        if (tcls && get_obj_name(tcls, tgt_cls, sizeof(tgt_cls))) {
            is_gameplay = str_icontains(tgt_cls, "Pawn");
        }
    }

    FreeCamPov pov{};
    if (g_has_last_game_pov) {
        pov = g_last_game_pov;
    } else if (ptr_plausible(cam) && g_cam_cache_off >= 0) {
        memcpy(&pov, reinterpret_cast<const uint8_t*>(cam) + g_cam_cache_off + g_cam_cache_pov_off, sizeof(pov));
    }

    if (!g_logged_camera_hook && (g_has_last_game_pov || ptr_plausible(cam))) {
        g_logged_camera_hook = true;
        char cam_cls[64] = "none";
        if (ptr_plausible(cam)) {
            if (void* c = get_obj_class(cam)) get_obj_name(c, cam_cls, sizeof(cam_cls));
        }
        log_printf("[ue3] Camera hook active via CalcSceneView: cam=%s target=%s POV=(%.1f, %.1f, %.1f) FOV=%.1f",
                   cam_cls, tgt_cls, (double)pov.location[0], (double)pov.location[1], (double)pov.location[2],
                   (double)pov.fov);
    }

    const bool override_now = g_pov_cb(is_gameplay, is_gameplay ? target : nullptr, &pov);
    sync_hud_visibility();
    if (override_now) {
        g_csv_override_pov = pov;
        g_csv_override_active = true;
    }

    g_in_calc_scene_view = true;
    void* view = g_orig_calc_scene_view(local_player, view_family, out_view_loc, out_view_rot, viewport, view_drawer);
    g_in_calc_scene_view = false;
    g_csv_override_active = false;
    return view;
}

void __fastcall hook_process_event(void* obj, void* func, void* parms, void* result)
{
    // During World Freeze, temporarily mask our headless WorldInfo::Pauser while HUD::PostRender
    // runs so Drakengard 3 doesn't force-hide the battle HUD, leaving visibility controlled by F7 (bShowHUD).
    void** pauser_slot = nullptr;
    void* saved_pauser = nullptr;
    if (g_mod_set_pauser.load(std::memory_order_relaxed) && g_wi_pauser_off >= 0 && g_fname_post_render >= 0 && obj &&
        func && obj == g_last_hud) {
        const int32_t pre_fn_idx = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(func) + kUObjName);
        if (pre_fn_idx == g_fname_post_render && is_valid_uobject(g_paused_world_info)) {
            pauser_slot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(g_paused_world_info) + g_wi_pauser_off);
            saved_pauser = *pauser_slot;
            if (saved_pauser != nullptr) {
                *pauser_slot = nullptr;
            } else {
                pauser_slot = nullptr;
            }
        }
    }

    g_orig_process_event(obj, func, parms, result);

    if (pauser_slot) {
        *pauser_slot = saved_pauser;
    }

    if (!g_pov_cb || !obj || !func) return;

    if (!g_reflection_ready.load(std::memory_order_acquire)) {
        if (!g_reflection_failed.load(std::memory_order_relaxed)) {
            ensure_reflection_ready();
        }
        return;
    }

    const int32_t fn_idx = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(func) + kUObjName);

    // Primary render-path override: intercept GetFOVAngle & GetPlayerViewPoint inside CalcSceneView
    if (g_orig_calc_scene_view) {
        if (!g_in_calc_scene_view || !parms) return;
        if (fn_idx == g_fname_get_fov_angle) {
            if (g_csv_override_active) {
                *reinterpret_cast<float*>(parms) = g_csv_override_pov.fov;
            } else {
                g_last_game_pov.fov = *reinterpret_cast<const float*>(parms);
            }
        } else if (fn_idx == g_fname_get_player_view_point) {
            auto* p = reinterpret_cast<uint8_t*>(parms);
            if (g_csv_override_active) {
                memcpy(p, g_csv_override_pov.location, 12);
                memcpy(p + 12, g_csv_override_pov.rotation, 12);
            } else {
                memcpy(g_last_game_pov.location, p, 12);
                memcpy(g_last_game_pov.rotation, p + 12, 12);
                g_has_last_game_pov = true;
            }
        }
        return;
    }

    // Fallback path if CalcSceneView was not hooked
    if (fn_idx != g_fname_update_camera && fn_idx != g_fname_player_tick) return;

    if (fn_idx == g_fname_update_camera) {
        char obj_cls[64];
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, obj_cls, sizeof(obj_cls)) && str_icontains(obj_cls, "Camera")) {
            g_seen_update_camera = true;
            apply_camera_pov_override(obj, "UpdateCamera");
        }
    } else if (!g_seen_update_camera && fn_idx == g_fname_player_tick && g_pc_camera_off >= 0) {
        char obj_cls[64];
        void* cls = get_obj_class(obj);
        if (cls && get_obj_name(cls, obj_cls, sizeof(obj_cls)) && str_icontains(obj_cls, "PlayerController")) {
            void* cam = nullptr;
            memcpy(&cam, reinterpret_cast<const uint8_t*>(obj) + g_pc_camera_off, sizeof(cam));
            if (ptr_plausible(cam)) {
                apply_camera_pov_override(cam, "PlayerTick");
            }
        }
    }
}

void __fastcall hook_is_draw_hud(void* obj, void* stack, void* result)
{
    g_orig_is_draw_hud(obj, stack, result);
    if (g_hud_cb && g_hud_cb() && result && !is_game_paused()) {
        *reinterpret_cast<uint32_t*>(result) = 0;
    }
}

}  // namespace

bool ue3_init(PovCallback pov_cb, HudHiddenCallback hud_cb)
{
    g_pov_cb = pov_cb;
    g_hud_cb = hud_cb;

    if (!locate_engine_globals()) return false;

    if (MH_CreateHook(g_process_event_addr, reinterpret_cast<void*>(&hook_process_event),
                      reinterpret_cast<void**>(&g_orig_process_event)) != MH_OK) {
        log_printf("[ue3] Failed to create ProcessEvent hook");
        return false;
    }
    if (MH_EnableHook(g_process_event_addr) != MH_OK) {
        log_printf("[ue3] Failed to enable ProcessEvent hook");
        return false;
    }
    log_printf("[ue3] Hooked UObject::ProcessEvent");

    if (g_is_draw_hud_addr) {
        if (MH_CreateHook(g_is_draw_hud_addr, reinterpret_cast<void*>(&hook_is_draw_hud),
                          reinterpret_cast<void**>(&g_orig_is_draw_hud)) == MH_OK &&
            MH_EnableHook(g_is_draw_hud_addr) == MH_OK) {
            log_printf("[ue3] Hooked ASqex03GameHUDexecIsDrawHUD");
        } else {
            log_printf("[ue3] Warning: Failed to hook ASqex03GameHUDexecIsDrawHUD");
        }
    }

    if (g_world_tick_addr) {
        if (MH_CreateHook(g_world_tick_addr, reinterpret_cast<void*>(&hook_world_tick),
                          reinterpret_cast<void**>(&g_orig_world_tick)) == MH_OK &&
            MH_EnableHook(g_world_tick_addr) == MH_OK) {
            log_printf("[ue3] Hooked UWorld::Tick");
        } else {
            g_orig_world_tick = nullptr;
            log_printf("[ue3] Warning: Failed to hook UWorld::Tick (will fallback to bPlayersOnly)");
        }
    }

    if (g_calc_scene_view_addr) {
        if (MH_CreateHook(g_calc_scene_view_addr, reinterpret_cast<void*>(&hook_calc_scene_view),
                          reinterpret_cast<void**>(&g_orig_calc_scene_view)) == MH_OK &&
            MH_EnableHook(g_calc_scene_view_addr) == MH_OK) {
            log_printf("[ue3] Hooked ULocalPlayer::CalcSceneView");
        } else {
            g_orig_calc_scene_view = nullptr;
            log_printf("[ue3] Warning: Failed to hook ULocalPlayer::CalcSceneView (will fallback to ProcessEvent)");
        }
    }

    return true;
}

void ue3_shutdown()
{
    restore_hidden_hud();
    ue3_set_world_frozen(false, nullptr);
    g_cached_world_info = nullptr;
    g_cached_world_info_cls = nullptr;
    if (g_calc_scene_view_addr) MH_DisableHook(g_calc_scene_view_addr);
    if (g_world_tick_addr) MH_DisableHook(g_world_tick_addr);
    if (g_is_draw_hud_addr) MH_DisableHook(g_is_draw_hud_addr);
    if (g_process_event_addr) MH_DisableHook(g_process_event_addr);
}

bool ue3_set_world_frozen(bool on, void* pawn)
{
    if (g_orig_world_tick) {
        if (on) {
            set_headless_pause(true);
            g_world_frozen.store(true, std::memory_order_relaxed);
            log_printf("[ue3] World frozen (UWorld::Tick, pauser=%d, audio=%d)",
                       g_mod_set_pauser.load(std::memory_order_relaxed) ? 1 : 0, g_mod_paused_audio ? 1 : 0);
        } else {
            g_world_frozen.store(false, std::memory_order_relaxed);
            set_headless_pause(false);
            log_printf("[ue3] World resumed (UWorld::Tick)");
        }
        return true;
    }

    // Fallback: reflection-based bPlayersOnly + pawn CustomTimeDilation (also kept for future selective freeze)
    ensure_reflection_ready();
    if (!g_reflection_ready.load(std::memory_order_acquire) || g_wi_players_only_off < 0 || !g_wi_players_only_mask) {
        return false;
    }

    void* wi = find_live_world_info();
    if (on) {
        if (!ptr_plausible(wi)) return false;
        g_frozen_world_info = wi;
        auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(wi) + g_wi_players_only_off);
        *flags |= g_wi_players_only_mask;
        apply_pawn_dilation_freeze(pawn);
        log_printf("[ue3] World frozen (WorldInfo=%p, pawn=%p)", wi, pawn);
        return true;
    } else {
        void* target_wi = ptr_plausible(wi) ? wi : g_frozen_world_info;
        if (ptr_plausible(target_wi)) {
            auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(target_wi) + g_wi_players_only_off);
            *flags &= ~g_wi_players_only_mask;
            if (g_wi_players_only_pending_off >= 0 && g_wi_players_only_pending_mask) {
                auto* pflags =
                    reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(target_wi) + g_wi_players_only_pending_off);
                *pflags &= ~g_wi_players_only_pending_mask;
            }
        }
        g_frozen_world_info = nullptr;
        restore_frozen_pawn_dilation();
        log_printf("[ue3] World resumed");
        return true;
    }
}

void ue3_hold_world_frozen(void* pawn)
{
    if (g_orig_world_tick) return;
    if (!g_reflection_ready.load(std::memory_order_acquire) || g_wi_players_only_off < 0 || !g_wi_players_only_mask)
        return;
    void* wi = find_live_world_info();
    if (!ptr_plausible(wi)) return;
    g_frozen_world_info = wi;
    auto* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(wi) + g_wi_players_only_off);
    if ((*flags & g_wi_players_only_mask) == 0) *flags |= g_wi_players_only_mask;
    if (pawn) apply_pawn_dilation_freeze(pawn);
}

bool ue3_get_actor_location(void* actor, float out_loc[3])
{
    if (!ptr_plausible(actor) || g_actor_location_off < 0 || !out_loc) return false;
    memcpy(out_loc, reinterpret_cast<const uint8_t*>(actor) + g_actor_location_off, 12);
    return isfinite(out_loc[0]) && isfinite(out_loc[1]) && isfinite(out_loc[2]);
}

}  // namespace dod3

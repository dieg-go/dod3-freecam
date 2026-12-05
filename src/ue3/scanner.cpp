#include "ue3/scanner.h"
#include "log.h"
#include <windows.h>
#include <ctype.h>
#include <string.h>

namespace dod3::ue3 {

namespace {

SectionView g_sec_text{};
SectionView g_sec_rdata{};
SectionView g_sec_data{};

}  // namespace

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

const SectionView& sec_text() { return g_sec_text; }
const SectionView& sec_rdata() { return g_sec_rdata; }
const SectionView& sec_data() { return g_sec_data; }

bool in_text_section(const void* addr)
{
    const auto* p = reinterpret_cast<const uint8_t*>(addr);
    return g_sec_text.start && p >= g_sec_text.start && p < g_sec_text.start + g_sec_text.size;
}

bool in_data_section(const uint8_t* addr)
{
    return addr >= g_sec_data.start && addr < g_sec_data.start + g_sec_data.size;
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

}  // namespace dod3::ue3

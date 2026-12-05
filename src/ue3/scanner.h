#pragma once
#include <stddef.h>
#include <stdint.h>

namespace dod3::ue3 {

struct SectionView {
    const uint8_t* start = nullptr;
    size_t size = 0;
};

bool init_pe_sections();
const SectionView& sec_text();
const SectionView& sec_rdata();
const SectionView& sec_data();

bool in_text_section(const void* addr);
bool in_data_section(const uint8_t* addr);

const uint8_t* find_bytes(const SectionView& sec, const void* needle, size_t len);
const uint8_t* find_lea_xref(const uint8_t* target);
const uint8_t* find_rip_data_before(const uint8_t* xref, size_t max_back, bool want_rex, uint8_t opcode);

void* find_native_exec(const char* name);
void* find_function_by_wide_string(const wchar_t* needle);
void* find_process_event();

bool ptr_plausible(const void* p);
bool ptr_plausible_unaligned(const void* p);
bool str_icontains(const char* hay, const char* needle);

}  // namespace dod3::ue3

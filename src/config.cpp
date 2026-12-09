#include "config.h"
#include "log.h"
#include <windows.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>

namespace dod3 {

namespace {

const char* const kBindName[kBinds] = {
    "DOD3_FREECAM_KEY",        "DOD3_FREECAM_FREEZE_KEY", "DOD3_FREECAM_HUD_KEY",    "DOD3_FREECAM_RESET_KEY",
    "DOD3_FREECAM_FORWARD",    "DOD3_FREECAM_BACK",       "DOD3_FREECAM_LEFT",       "DOD3_FREECAM_RIGHT",
    "DOD3_FREECAM_UP",         "DOD3_FREECAM_DOWN",       "DOD3_FREECAM_ROLL_LEFT",  "DOD3_FREECAM_ROLL_RIGHT",
    "DOD3_FREECAM_FAST",       "DOD3_FREECAM_SLOW",       "DOD3_FREECAM_FOV_IN",     "DOD3_FREECAM_FOV_OUT",
};

const char* const kBindDefaults[kBinds] = {
    "6", "8", "7", "R", "W", "S", "A", "D", "E", "Q", "Z", "X", "LShift", "LCtrl", "Minus", "Equals",
};

std::string trim(const std::string& s)
{
    size_t a = 0;
    while (a < s.size() && isspace((unsigned char)s[a])) a++;
    size_t b = s.size();
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

std::string to_lower(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

int parse_single_vk(const std::string& token_in)
{
    const std::string t = to_lower(token_in);
    if (t.size() == 1) {
        const char c = t[0];
        if (c >= 'a' && c <= 'z') return 'A' + (c - 'a');
        if (c >= '0' && c <= '9') return '0' + (c - '0');
    }
    if (t.size() >= 2 && t[0] == 'f') {
        int n = atoi(t.c_str() + 1);
        if (n >= 1 && n <= 24) return VK_F1 + (n - 1);
    }
    if (t == "space") return VK_SPACE;
    if (t == "lshift" || t == "leftshift") return VK_LSHIFT;
    if (t == "rshift" || t == "rightshift") return VK_RSHIFT;
    if (t == "shift") return VK_SHIFT;
    if (t == "lctrl" || t == "leftctrl" || t == "lcontrol") return VK_LCONTROL;
    if (t == "rctrl" || t == "rightctrl" || t == "rcontrol") return VK_RCONTROL;
    if (t == "ctrl" || t == "control") return VK_CONTROL;
    if (t == "lalt" || t == "leftalt") return VK_LMENU;
    if (t == "ralt" || t == "rightalt") return VK_RMENU;
    if (t == "alt") return VK_MENU;
    if (t == "tab") return VK_TAB;
    if (t == "enter" || t == "return") return VK_RETURN;
    if (t == "esc" || t == "escape") return VK_ESCAPE;
    if (t == "backspace") return VK_BACK;
    if (t == "minus" || t == "-") return VK_OEM_MINUS;
    if (t == "equals" || t == "plus" || t == "=") return VK_OEM_PLUS;
    if (t == "lbracket" || t == "[") return VK_OEM_4;
    if (t == "rbracket" || t == "]") return VK_OEM_6;
    if (t == "up") return VK_UP;
    if (t == "down") return VK_DOWN;
    if (t == "left") return VK_LEFT;
    if (t == "right") return VK_RIGHT;
    if (t == "insert" || t == "ins") return VK_INSERT;
    if (t == "delete" || t == "del") return VK_DELETE;
    if (t == "home") return VK_HOME;
    if (t == "end") return VK_END;
    if (t == "pageup" || t == "pgup") return VK_PRIOR;
    if (t == "pagedown" || t == "pgdn") return VK_NEXT;
    if (t == "num0" || t == "numpad0") return VK_NUMPAD0;
    if (t == "num1" || t == "numpad1") return VK_NUMPAD1;
    if (t == "num2" || t == "numpad2") return VK_NUMPAD2;
    if (t == "num3" || t == "numpad3") return VK_NUMPAD3;
    if (t == "num4" || t == "numpad4") return VK_NUMPAD4;
    if (t == "num5" || t == "numpad5") return VK_NUMPAD5;
    if (t == "num6" || t == "numpad6") return VK_NUMPAD6;
    if (t == "num7" || t == "numpad7") return VK_NUMPAD7;
    if (t == "num8" || t == "numpad8") return VK_NUMPAD8;
    if (t == "num9" || t == "numpad9") return VK_NUMPAD9;
    if (t == "numadd" || t == "add") return VK_ADD;
    if (t == "numsub" || t == "subtract") return VK_SUBTRACT;
    if (t == "tilde" || t == "grave") return VK_OEM_3;
    return 0;
}

}  // namespace

int config_parse_keys(const char* str, int* out_vks, int max_vks)
{
    if (!str || !out_vks || max_vks <= 0) return 0;
    int count = 0;
    const char* p = str;
    while (*p && count < max_vks) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        const char* start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',') p++;
        std::string tok(start, p - start);
        int vk = parse_single_vk(tok);
        if (vk != 0) out_vks[count++] = vk;
    }
    return count;
}

void config_load(const wchar_t* dir, FreeCamConfig& cfg)
{
    std::unordered_map<std::string, std::string> kv;
    std::wstring path = std::wstring(dir ? dir : L".") + L"\\dod3_freecam.ini";
    if (FILE* f = _wfopen(path.c_str(), L"r")) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            const size_t hash = s.find_first_of("#;");
            if (hash != std::string::npos) s.resize(hash);
            s = trim(s);
            if (s.empty() || s[0] == '[') continue;
            const size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim(s.substr(0, eq));
            std::string v = trim(s.substr(eq + 1));
            if (!k.empty()) kv[k] = v;
        }
        fclose(f);
        log_printf("Loaded config from dod3_freecam.ini (%zu keys)", kv.size());
    } else {
        log_printf("dod3_freecam.ini not found; using defaults");
    }

    auto get_str = [&](const char* name) -> const char* {
        if (const char* env = getenv(name)) return env;
        auto it = kv.find(name);
        return it != kv.end() ? it->second.c_str() : nullptr;
    };
    auto get_bool = [&](const char* name, bool def) -> bool {
        const char* v = get_str(name);
        if (!v) return def;
        return strcmp(v, "0") != 0 && _stricmp(v, "false") != 0;
    };
    auto get_float = [&](const char* name, float lo, float hi, float def) -> float {
        const char* v = get_str(name);
        if (!v) return def;
        const double d = atof(v);
        return (d >= lo && d <= hi) ? (float)d : def;
    };

    cfg.enabled = get_bool("DOD3_FREECAM", true);
    cfg.cutscenes = get_bool("DOD3_FREECAM_CUTSCENES", true);
    cfg.mouse_look = get_bool("DOD3_FREECAM_MOUSE", true);
    cfg.world_up = get_bool("DOD3_FREECAM_WORLD_UP", false);
    cfg.log_view = get_bool("DOD3_FREECAM_LOG", false);
    cfg.start_frozen = get_bool("DOD3_FREECAM_START_FROZEN", true);
    cfg.start_hide_hud = get_bool("DOD3_FREECAM_START_HIDE_HUD", true);
    cfg.face_editor = get_bool("DOD3_FACE_EDITOR", false);

    cfg.speed = get_float("DOD3_FREECAM_SPEED", 5.0f, 40000.0f, 600.0f);
    cfg.sens = get_float("DOD3_FREECAM_SENS", 0.05f, 20.0f, 1.0f);
    cfg.smooth = get_float("DOD3_FREECAM_SMOOTH", 0.0f, 0.9f, 0.35f);
    cfg.accel = get_float("DOD3_FREECAM_ACCEL", 1.0f, 60.0f, 14.0f);
    cfg.fov_step = get_float("DOD3_FREECAM_FOV_STEP", 0.5f, 30.0f, 2.0f);

    for (int b = 0; b < kBinds; b++) {
        const char* v = get_str(kBindName[b]);
        const char* use = (v && *v) ? v : kBindDefaults[b];
        cfg.bind_raw[b] = use;
        cfg.nkeys[b] = config_parse_keys(use, cfg.keys[b], 4);
    }
}

}  // namespace dod3

#include "switches.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <mutex>
#include <string>

#include "log.h"
#include "os.h"

namespace switches {
namespace {
std::once_flag g_once;
std::map<std::string, std::string> g_ini;

void load() {
    std::call_once(g_once, [] {
        FILE* f = fopen((g_user_root + "/botw360.ini").c_str(), "rb");
        if (!f) return;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            std::string s = line;
            size_t hash = s.find('#');
            if (hash != std::string::npos) s.resize(hash);
            size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            auto trim = [](std::string t) {
                size_t a = t.find_first_not_of(" \t\r\n"), b = t.find_last_not_of(" \t\r\n");
                return a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
            };
            std::string k = trim(s.substr(0, eq)), v = trim(s.substr(eq + 1));
            if (!k.empty()) g_ini[k] = v;
        }
        fclose(f);
        for (const auto& kv : g_ini) LOG("switch %s=%s (botw360.ini)", kv.first.c_str(), kv.second.c_str());
    });
}
}  // namespace

const char* get(const char* name) {
#if !defined(__XSDK__)
    if (const char* e = getenv(name)) return e;
#endif
    load();
    auto it = g_ini.find(name);
    return it == g_ini.end() ? nullptr : it->second.c_str();
}
bool on(const char* name) {
    const char* v = get(name);
    return v && *v && strcmp(v, "0") != 0;
}
}  // namespace switches

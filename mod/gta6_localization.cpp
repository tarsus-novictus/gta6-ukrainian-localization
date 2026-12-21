// GTA 6 Universal Localization Runtime Mod (v2.0)
// Language-agnostic runtime localization loader for LarpCity (`Larp\mods\`).
// Supports:
//   - LOCDB v2 (`LOCD`, global + 64-bit table_fingerprint collision overrides)
//   - UKDB v1 (`UKDB`, backward compatibility)
//   - Optional `<DLL name>.ini` next to the DLL (`active_db=uk_UA.locdb`, `hot_reload=1`, `lqa_log=1`)
//   - Crash-safe Hot-Reload (retains old UTF-8 string pool generations in memory; never frees live pointers)
//   - Live JSONL LQA diagnostics (`<DLL name>.lqa.jsonl`) for GTA 6 Localization Studio
// Never modifies any game files on disk (`G:\GTA6` stays strictly untouched).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kLocdMagic = 0x44434F4Cu;  // "LOCD" little-endian
constexpr uint32_t kUkdbMagic = 0x42444B55u;  // "UKDB" little-endian
constexpr uint32_t kLocdVersion = 2u;
constexpr uint32_t kUkdbVersion = 1u;

struct ModConfig {
    std::string active_db;  // relative to DLL dir or absolute
    bool hot_reload = false;
    bool log = false;
    bool lqa_log = false;
};

struct ActiveDatabase {
    std::string source_path;
    std::string lang_code;
    FILETIME last_write_time{};
    uintptr_t pool_begin = 0;
    uintptr_t pool_end = 0;
    std::unordered_map<uint32_t, const char*> globals;
    std::unordered_map<uint64_t, std::unordered_map<uint32_t, const char*>> overrides;
};

struct YldbSnapshot {
    uint32_t entry_count;
    uint32_t ngroups;
    uint64_t fingerprint;
    uint32_t db_generation;
    uintptr_t sample_slot_addr;
};

std::string g_dll_dir;
std::string g_dll_stem;
std::string g_ini_path;
std::string g_log_path;
std::string g_lqa_log_path;
std::string g_lqa_sentinel_path;
ModConfig g_cfg;

HANDLE g_stop_event = nullptr;
HANDLE g_worker_thread = nullptr;

// Keep every loaded pool generation alive for process lifetime so cached game pointers never dangle on hot-reload
std::vector<std::unique_ptr<std::vector<char>>> g_pool_generations;
uint32_t g_db_generation = 0;
ActiveDatabase g_db;
std::unordered_map<uintptr_t, YldbSnapshot> g_seen_yldb;

void InitPaths(HMODULE hModule) {
    char buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameA(hModule, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string full(buf, n);
        size_t slash = full.find_last_of("\\/");
        g_dll_dir = (slash != std::string::npos) ? full.substr(0, slash) : ".";
        std::string fname = (slash != std::string::npos) ? full.substr(slash + 1) : full;
        size_t dot = fname.find_last_of('.');
        g_dll_stem = (dot != std::string::npos && dot > 0) ? fname.substr(0, dot) : fname;
    } else {
        g_dll_dir = ".";
        g_dll_stem = "GTA6 Localization";
    }
    if (g_dll_stem.empty()) {
        g_dll_stem = "GTA6 Localization";
    }
    g_ini_path = g_dll_dir + "\\" + g_dll_stem + ".ini";
    g_log_path = g_dll_dir + "\\" + g_dll_stem + ".log";
    g_lqa_log_path = g_dll_dir + "\\" + g_dll_stem + ".lqa.jsonl";
    g_lqa_sentinel_path = g_dll_dir + "\\" + g_dll_stem + ".lqa";
}

void LogMsg(const char* fmt, ...) {
    if (!g_cfg.log) return;
    FILE* f = nullptr;
    fopen_s(&f, g_log_path.c_str(), "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

void LogLqaJsonLine(uint64_t fp, uint32_t entries, int patched, int unmatched, const std::vector<uint32_t>& sample_hashes) {
    if (!g_cfg.lqa_log) return;
    FILE* f = nullptr;
    fopen_s(&f, g_lqa_log_path.c_str(), "a");
    if (!f) return;
    fprintf(
        f,
        "{\"ts\":%llu,\"lang\":\"%s\",\"fp\":\"%016llx\",\"entries\":%u,\"patched\":%d,\"unmatched\":%d,\"sample_unmatched\":[",
        static_cast<unsigned long long>(GetTickCount64()),
        g_db.lang_code.c_str(),
        static_cast<unsigned long long>(fp),
        entries,
        patched,
        unmatched
    );
    for (size_t i = 0; i < sample_hashes.size(); ++i) {
        if (i > 0) fprintf(f, ",");
        fprintf(f, "\"%08x\"", sample_hashes[i]);
    }
    fprintf(f, "]}\n");
    fclose(f);
}

std::string TrimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

void LoadIniConfig() {
    FILE* f = nullptr;
    fopen_s(&f, g_ini_path.c_str(), "r");
    if (!f) {
        std::string legacy_ini = g_dll_dir + "\\gta6_loc.ini";
        fopen_s(&f, legacy_ini.c_str(), "r");
    }
    if (f) {
        char line[512]{};
        while (fgets(line, sizeof(line), f)) {
            std::string s = TrimStr(line);
            if (s.empty() || s[0] == '#' || s[0] == ';' || s[0] == '[') continue;
            size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string key = TrimStr(s.substr(0, eq));
            std::string val = TrimStr(s.substr(eq + 1));
            if (key == "active_db") {
                g_cfg.active_db = val;
            } else if (key == "hot_reload") {
                g_cfg.hot_reload = (val == "1" || val == "true" || val == "yes");
            } else if (key == "log") {
                g_cfg.log = (val == "1" || val == "true" || val == "yes");
            } else if (key == "lqa_log") {
                g_cfg.lqa_log = (val == "1" || val == "true" || val == "yes");
            }
        }
        fclose(f);
    }

    // Also enable LQA log if sentinel file `<DLL name>.lqa` (or legacy `gta6_loc.lqa`) exists next to DLL
    if (!g_cfg.lqa_log) {
        std::string legacy_sentinel = g_dll_dir + "\\gta6_loc.lqa";
        if (GetFileAttributesA(g_lqa_sentinel_path.c_str()) != INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA(legacy_sentinel.c_str()) != INVALID_FILE_ATTRIBUTES) {
            g_cfg.lqa_log = true;
        }
    }
}

bool GetFileWriteTime(const std::string& path, FILETIME& out_ft) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    out_ft = fad.ftLastWriteTime;
    return true;
}

std::string ResolveDatabasePath() {
    if (!g_cfg.active_db.empty()) {
        if (g_cfg.active_db.find(':') != std::string::npos || g_cfg.active_db.rfind("\\\\", 0) == 0) {
            return g_cfg.active_db;
        }
        return g_dll_dir + "\\" + g_cfg.active_db;
    }

    // Auto-discover first *.locdb in DLL folder
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA((g_dll_dir + "\\*.locdb").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        std::string found = g_dll_dir + "\\" + fd.cFileName;
        FindClose(h);
        return found;
    }

    return "";
}

bool LoadDatabaseFromPath(const std::string& path) {
    if (path.empty()) return false;
    FILE* f = nullptr;
    fopen_s(&f, path.c_str(), "rb");
    if (!f) return false;

    _fseeki64(f, 0, SEEK_END);
    int64_t fsize = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (fsize < 16) {
        fclose(f);
        return false;
    }

    uint32_t magic = 0;
    uint32_t version = 0;
    if (fread(&magic, 4, 1, f) != 1 || fread(&version, 4, 1, f) != 1) {
        fclose(f);
        return false;
    }

    ActiveDatabase next_db;
    next_db.source_path = path;
    GetFileWriteTime(path, next_db.last_write_time);

    auto new_pool = std::make_unique<std::vector<char>>();

    if (magic == kLocdMagic && version == kLocdVersion) {
        if (fsize < 32) {
            fclose(f);
            return false;
        }
        uint32_t global_count = 0, override_count = 0, flags = 0;
        char lang_raw[12]{};
        if (fread(&global_count, 4, 1, f) != 1 ||
            fread(&override_count, 4, 1, f) != 1 ||
            fread(&flags, 4, 1, f) != 1 ||
            fread(lang_raw, 1, 12, f) != 12) {
            fclose(f);
            return false;
        }
        (void)flags;
        lang_raw[11] = '\0';
        next_db.lang_code = lang_raw[0] ? std::string(lang_raw) : "custom";

        size_t global_bytes = static_cast<size_t>(global_count) * 8;
        size_t override_bytes = static_cast<size_t>(override_count) * 16;
        if (32 + global_bytes + override_bytes > static_cast<size_t>(fsize)) {
            LogMsg("[gta6_loc] ERROR: truncated LOCDB v2 index in %s", path.c_str());
            fclose(f);
            return false;
        }

        std::vector<uint32_t> global_raw(static_cast<size_t>(global_count) * 2);
        if (global_count > 0 && fread(global_raw.data(), 8, global_count, f) != global_count) {
            fclose(f);
            return false;
        }

        struct OverrideRec {
            uint64_t fp;
            uint32_t kh;
            uint32_t soff;
        };
        static_assert(sizeof(OverrideRec) == 16, "OverrideRec must be 16 bytes");
        std::vector<OverrideRec> override_raw(override_count);
        if (override_count > 0 && fread(override_raw.data(), 16, override_count, f) != override_count) {
            fclose(f);
            return false;
        }

        size_t pool_bytes = static_cast<size_t>(fsize) - 32 - global_bytes - override_bytes;
        new_pool->resize(pool_bytes + 1, '\0');
        if (pool_bytes > 0 && fread(new_pool->data(), 1, pool_bytes, f) != pool_bytes) {
            fclose(f);
            return false;
        }
        fclose(f);

        next_db.globals.reserve(global_count + 16);
        for (uint32_t i = 0; i < global_count; ++i) {
            uint32_t kh = global_raw[i * 2];
            uint32_t soff = global_raw[i * 2 + 1];
            if (soff < pool_bytes) {
                next_db.globals[kh] = new_pool->data() + soff;
            }
        }
        for (const auto& rec : override_raw) {
            if (rec.soff < pool_bytes) {
                next_db.overrides[rec.fp][rec.kh] = new_pool->data() + rec.soff;
            }
        }
    } else if (magic == kUkdbMagic && version == kUkdbVersion) {
        uint32_t count = 0, flags = 0;
        if (fread(&count, 4, 1, f) != 1 || fread(&flags, 4, 1, f) != 1) {
            fclose(f);
            return false;
        }
        (void)flags;
        next_db.lang_code = "uk_UA";
        size_t index_bytes = static_cast<size_t>(count) * 8;
        if (16 + index_bytes > static_cast<size_t>(fsize)) {
            fclose(f);
            return false;
        }
        std::vector<uint32_t> index_raw(static_cast<size_t>(count) * 2);
        if (count > 0 && fread(index_raw.data(), 8, count, f) != count) {
            fclose(f);
            return false;
        }
        size_t pool_bytes = static_cast<size_t>(fsize) - 16 - index_bytes;
        new_pool->resize(pool_bytes + 1, '\0');
        if (pool_bytes > 0 && fread(new_pool->data(), 1, pool_bytes, f) != pool_bytes) {
            fclose(f);
            return false;
        }
        fclose(f);

        next_db.globals.reserve(count + 16);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t kh = index_raw[i * 2];
            uint32_t soff = index_raw[i * 2 + 1];
            if (soff < pool_bytes) {
                next_db.globals[kh] = new_pool->data() + soff;
            }
        }
    } else {
        LogMsg("[gta6_loc] ERROR: unsupported DB magic=0x%08x ver=%u in %s", magic, version, path.c_str());
        fclose(f);
        return false;
    }

    next_db.pool_begin = reinterpret_cast<uintptr_t>(new_pool->data());
    next_db.pool_end = next_db.pool_begin + new_pool->size();

    g_pool_generations.push_back(std::move(new_pool));
    g_db = std::move(next_db);
    g_db_generation++;
    g_seen_yldb.clear();  // Force re-patch of all live YLDBs on hot-reload

    LogMsg(
        "[gta6_loc] Loaded gen#%u [%s]: %zu globals, %zu override tables (%zu pool bytes) from %s",
        g_db_generation,
        g_db.lang_code.c_str(),
        g_db.globals.size(),
        g_db.overrides.size(),
        g_pool_generations.back()->size(),
        path.c_str()
    );
    return !g_db.globals.empty() || !g_db.overrides.empty();
}

static bool IsReadablePtr(const void* ptr, size_t bytes) {
    if (bytes == 0) return true;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    DWORD p = mbi.Protect & 0xFF;
    bool ok = (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
               p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE);
    if (!ok) return false;
    uintptr_t start = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return start + bytes >= start && start + bytes <= end;
}

static bool IsWritablePtr(void* ptr, size_t bytes) {
    if (bytes == 0) return true;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    DWORD p = mbi.Protect & 0xFF;
    bool ok = (p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE);
    if (!ok) return false;
    uintptr_t start = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return start + bytes >= start && start + bytes <= end;
}

static uint64_t ComputeTableFingerprint(uint32_t entry_count, uint32_t ngroups, const uint8_t* hm, uint32_t grp_cnt) {
    uint64_t xor_h = 0;
    uint64_t sum_h = 0;
    uint64_t mix_h = 0;
    for (uint32_t g = 0; g < grp_cnt; ++g) {
        const uint8_t* grp = hm + static_cast<size_t>(g) * 0x110;
        for (uint32_t s = 0; s < 16; ++s) {
            if (grp[s] == 0x80) continue;
            uint32_t kh = *reinterpret_cast<const uint32_t*>(grp + 16 + s * 16);
            xor_h ^= static_cast<uint64_t>(kh);
            sum_h += static_cast<uint64_t>(kh);
            mix_h += static_cast<uint64_t>(kh) * 0x9E3779B97F4A7C15ULL;
        }
    }
    uint64_t h = 0xCBF29CE484222325ULL;
    const uint64_t vals[5] = {
        static_cast<uint64_t>(entry_count),
        static_cast<uint64_t>(ngroups),
        xor_h,
        sum_h,
        mix_h
    };
    for (uint64_t v : vals) {
        h = (h ^ v) * 0x100000001B3ULL;
    }
    return h;
}

static bool IsInAnyModPool(uint64_t p) {
    for (const auto& gen : g_pool_generations) {
        uintptr_t b = reinterpret_cast<uintptr_t>(gen->data());
        uintptr_t e = b + gen->size();
        if (p >= b && p < e) return true;
    }
    return false;
}

static int TryPatchYldbAt(uint8_t* base, size_t avail) {
    if (avail < 0x60) return 0;
    if (*reinterpret_cast<const uint32_t*>(base + 0x10) != 0x50524430u) return 0;

    uint64_t sec_ptr_raw = *reinterpret_cast<const uint64_t*>(base + 0x38);
    uint16_t sec_cnt = *reinterpret_cast<const uint16_t*>(base + 0x4C);
    if (sec_cnt < 4 || sec_cnt > 32) return 0;

    // Skip unfixed/raw YLDB buffers (relative 0x50000000 pointers) until RAGE 9 finishes relocation
    if ((sec_ptr_raw & 0xFFFFFFFFF0000000ULL) == 0x0000000050000000ULL) {
        return 0;
    }
    if (sec_ptr_raw <= 0x10000ULL || !IsReadablePtr(reinterpret_cast<void*>(sec_ptr_raw), sec_cnt * 16)) {
        return 0;
    }
    uint8_t* sec_tbl = reinterpret_cast<uint8_t*>(sec_ptr_raw);

    struct SecInfo {
        uint32_t hash;
        uint32_t size;
        uint8_t* ptr;
    };
    struct PoolRange {
        uintptr_t begin;
        uintptr_t end;
    };
    SecInfo secs[32]{};
    PoolRange yldb_pools[32]{};
    int yldb_pool_cnt = 0;
    int idx_offtbl = -1, idx_root = -1, idx_hmap = -1, idx_gramtbl = -1, idx_gramvar = -1;
    for (uint16_t i = 0; i < sec_cnt; ++i) {
        uint32_t sh = *reinterpret_cast<const uint32_t*>(sec_tbl + i * 16);
        uint32_t ss = *reinterpret_cast<const uint32_t*>(sec_tbl + i * 16 + 4);
        uint64_t sp = *reinterpret_cast<const uint64_t*>(sec_tbl + i * 16 + 8);
        if ((sp & 0xFFFFFFFFF0000000ULL) == 0x0000000050000000ULL) {
            return 0;  // Section pointers not fixed up yet
        }
        uint8_t* resolved = nullptr;
        if (sp > 0x10000ULL && IsReadablePtr(reinterpret_cast<void*>(sp), ss)) {
            resolved = reinterpret_cast<uint8_t*>(sp);
        }
        secs[i] = {sh, ss, resolved};
        if (sh == 0xA8478889u) idx_offtbl = i;
        else if (sh == 0x99331089u) idx_root = i;
        else if (sh == 0x00000101u) idx_hmap = i;
        else if (sh == 0x956A9DF5u) idx_gramtbl = i;
        else if (sh == 0x10075946u) idx_gramvar = i;
        else if (sh == 0x00000010u && resolved && ss > 0 && yldb_pool_cnt < 32) {
            uintptr_t pb = reinterpret_cast<uintptr_t>(resolved);
            yldb_pools[yldb_pool_cnt++] = {pb, pb + ss};
        }
    }

    auto is_in_yldb_pool = [&](uint64_t p) -> bool {
        for (int i = 0; i < yldb_pool_cnt; ++i) {
            if (p >= yldb_pools[i].begin && p < yldb_pools[i].end) return true;
        }
        return false;
    };

    if (idx_root < 0 || idx_hmap < 0 || yldb_pool_cnt == 0) return 0;
    if (!secs[idx_root].ptr || !secs[idx_hmap].ptr) return 0;
    bool has_offtbl = (idx_offtbl >= 0 && secs[idx_offtbl].ptr != nullptr);
    bool has_gramtbl = (idx_gramtbl >= 0 && secs[idx_gramtbl].ptr != nullptr &&
                        idx_gramvar >= 0 && secs[idx_gramvar].ptr != nullptr);
    if (!has_offtbl && !has_gramtbl) return 0;
    if (secs[idx_root].size < 8) return 0;

    uint32_t ngroups = *reinterpret_cast<const uint32_t*>(secs[idx_root].ptr);
    uint32_t entry_count = *reinterpret_cast<const uint32_t*>(secs[idx_root].ptr + 4);
    if (entry_count == 0 || entry_count > 100000) return 0;

    uint32_t grp_cnt = secs[idx_hmap].size / 0x110;
    uint8_t* hm = secs[idx_hmap].ptr;
    uint64_t fp = ComputeTableFingerprint(entry_count, ngroups, hm, grp_cnt);

    uintptr_t key_base = reinterpret_cast<uintptr_t>(base);
    auto seen_it = g_seen_yldb.find(key_base);
    bool cache_valid = false;
    if (seen_it != g_seen_yldb.end() &&
        seen_it->second.entry_count == entry_count &&
        seen_it->second.ngroups == ngroups &&
        seen_it->second.fingerprint == fp &&
        seen_it->second.db_generation == g_db_generation) {
        uintptr_t sample_addr = seen_it->second.sample_slot_addr;
        if (sample_addr == 0) {
            cache_valid = true;
        } else if (IsReadablePtr(reinterpret_cast<const void*>(sample_addr), 8)) {
            uint64_t cur_ptr = *reinterpret_cast<const uint64_t*>(sample_addr);
            cache_valid = (cur_ptr >= g_db.pool_begin && cur_ptr < g_db.pool_end);
        }
    }
    if (cache_valid) {
        return 0;
    }

    const std::unordered_map<uint32_t, const char*>* table_overrides = nullptr;
    auto ov_it = g_db.overrides.find(fp);
    if (ov_it != g_db.overrides.end()) {
        table_overrides = &ov_it->second;
    }

    uintptr_t offtbl_addr = has_offtbl ? reinterpret_cast<uintptr_t>(secs[idx_offtbl].ptr) : 0;
    size_t offtbl_size = has_offtbl ? secs[idx_offtbl].size : 0;
    uintptr_t gramtbl_addr = has_gramtbl ? reinterpret_cast<uintptr_t>(secs[idx_gramtbl].ptr) : 0;
    size_t gramtbl_size = has_gramtbl ? secs[idx_gramtbl].size : 0;
    uintptr_t gramvar_addr = has_gramtbl ? reinterpret_cast<uintptr_t>(secs[idx_gramvar].ptr) : 0;
    size_t gramvar_size = has_gramtbl ? secs[idx_gramvar].size : 0;

    int patched = 0;
    int unmatched = 0;
    bool unfixed_seen = false;
    uintptr_t sample_slot_addr = 0;
    std::vector<uint32_t> sample_unmatched;
    sample_unmatched.reserve(5);

    auto is_blank_pool_str = [&](uint64_t ptr) -> bool {
        if (ptr == 0) return true;
        uintptr_t pool_end = 0;
        for (int i = 0; i < yldb_pool_cnt; ++i) {
            if (ptr >= yldb_pools[i].begin && ptr < yldb_pools[i].end) {
                pool_end = yldb_pools[i].end;
                break;
            }
        }
        if (pool_end == 0) return false;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
        const uint8_t* end = reinterpret_cast<const uint8_t*>(pool_end);
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            ++p;
        }
        return (p < end && *p == '\0');
    };

    auto is_empty_yldb_slot = [&](uint64_t vref) -> bool {
        if (has_offtbl && vref >= offtbl_addr && vref + 16 <= offtbl_addr + offtbl_size) {
            uint64_t q1 = *reinterpret_cast<const uint64_t*>(vref + 8);
            return is_blank_pool_str(q1);
        }
        if (has_gramtbl && vref >= gramtbl_addr && vref + 32 <= gramtbl_addr + gramtbl_size) {
            uint32_t vcount = *reinterpret_cast<const uint32_t*>(vref + 8);
            uint64_t vptr = *reinterpret_cast<const uint64_t*>(vref + 16);
            if (vcount == 0) return true;
            if (vcount <= 64) {
                size_t need_bytes = static_cast<size_t>(vcount) * 32;
                if (vptr >= gramvar_addr && vptr + need_bytes <= gramvar_addr + gramvar_size) {
                    const uint8_t* base_v = reinterpret_cast<const uint8_t*>(vptr);
                    for (uint32_t k = 0; k < vcount; ++k) {
                        uint64_t sq0 = *reinterpret_cast<const uint64_t*>(base_v + static_cast<size_t>(k) * 32);
                        if (!is_blank_pool_str(sq0)) return false;
                    }
                    return true;
                }
            }
        }
        return false;
    };

    for (uint32_t g = 0; g < grp_cnt; ++g) {
        uint8_t* grp = hm + static_cast<size_t>(g) * 0x110;
        for (uint32_t s = 0; s < 16; ++s) {
            if (grp[s] == 0x80) continue;
            uint8_t* slot = grp + 16 + s * 16;
            uint32_t khash = *reinterpret_cast<const uint32_t*>(slot);

            const char* target_str = nullptr;
            if (table_overrides) {
                auto tit = table_overrides->find(khash);
                if (tit != table_overrides->end()) target_str = tit->second;
            }
            if (!target_str) {
                auto git = g_db.globals.find(khash);
                if (git != g_db.globals.end()) target_str = git->second;
            }

            if (!target_str) {
                uint64_t vref = *reinterpret_cast<const uint64_t*>(slot + 8);
                if (!is_empty_yldb_slot(vref)) {
                    unmatched++;
                    if (g_cfg.lqa_log && sample_unmatched.size() < 5) {
                        sample_unmatched.push_back(khash);
                    }
                }
                continue;
            }

            uint64_t vref = *reinterpret_cast<const uint64_t*>(slot + 8);
            bool handled = false;

            if (has_offtbl && vref >= offtbl_addr && vref + 16 <= offtbl_addr + offtbl_size) {
                handled = true;
                uint8_t* entry_ptr = reinterpret_cast<uint8_t*>(vref);
                uint64_t q1 = *reinterpret_cast<const uint64_t*>(entry_ptr + 8);
                if (q1 >= g_db.pool_begin && q1 < g_db.pool_end) {
                    if (sample_slot_addr == 0) {
                        sample_slot_addr = reinterpret_cast<uintptr_t>(entry_ptr + 8);
                    }
                } else if ((is_in_yldb_pool(q1) || IsInAnyModPool(q1)) && IsWritablePtr(entry_ptr + 8, 8)) {
                    *reinterpret_cast<uint64_t*>(entry_ptr + 8) = reinterpret_cast<uintptr_t>(target_str);
                    if (sample_slot_addr == 0) {
                        sample_slot_addr = reinterpret_cast<uintptr_t>(entry_ptr + 8);
                    }
                    patched++;
                } else if (q1 != 0) {
                    unfixed_seen = true;
                }
            }

            if (!handled && has_gramtbl && vref >= gramtbl_addr && vref + 32 <= gramtbl_addr + gramtbl_size) {
                handled = true;
                uint8_t* gram_entry = reinterpret_cast<uint8_t*>(vref);
                uint32_t vcount = *reinterpret_cast<const uint32_t*>(gram_entry + 8);
                uint64_t vptr = *reinterpret_cast<const uint64_t*>(gram_entry + 16);
                if (vcount > 0 && vcount <= 64) {
                    size_t need_bytes = static_cast<size_t>(vcount) * 32;
                    if (vptr >= gramvar_addr && vptr + need_bytes <= gramvar_addr + gramvar_size) {
                        uint8_t* variants_base = reinterpret_cast<uint8_t*>(vptr);
                        bool entry_patched = false;
                        for (uint32_t k = 0; k < vcount; ++k) {
                            uint8_t* var_ptr = variants_base + static_cast<size_t>(k) * 32;
                            uint64_t sq0 = *reinterpret_cast<const uint64_t*>(var_ptr);
                            if (sq0 >= g_db.pool_begin && sq0 < g_db.pool_end) {
                                if (sample_slot_addr == 0) {
                                    sample_slot_addr = reinterpret_cast<uintptr_t>(var_ptr);
                                }
                            } else if ((is_in_yldb_pool(sq0) || IsInAnyModPool(sq0)) && IsWritablePtr(var_ptr, 8)) {
                                *reinterpret_cast<uint64_t*>(var_ptr) = reinterpret_cast<uintptr_t>(target_str);
                                if (sample_slot_addr == 0) {
                                    sample_slot_addr = reinterpret_cast<uintptr_t>(var_ptr);
                                }
                                entry_patched = true;
                            } else if (sq0 != 0) {
                                unfixed_seen = true;
                            }
                        }
                        if (entry_patched) {
                            patched++;
                        }
                    } else if (vptr != 0) {
                        unfixed_seen = true;
                    }
                }
            }

            if (!handled) {
                unfixed_seen = true;
            }
        }
    }

    if (!unfixed_seen) {
        g_seen_yldb[key_base] = {entry_count, ngroups, fp, g_db_generation, sample_slot_addr};
    }
    if (patched > 0) {
        LogMsg(
            "[gta6_loc] Patched YLDB @0x%p (fp=%016llx entries=%u): %d -> [%s]",
            base,
            static_cast<unsigned long long>(fp),
            entry_count,
            patched,
            g_db.lang_code.c_str()
        );
    }
    LogLqaJsonLine(fp, entry_count, patched, unmatched, sample_unmatched);
    return patched;
}

static int TryPatchYldbSafe(uint8_t* base, size_t avail) {
    __try {
        return TryPatchYldbAt(base, avail);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static int ScanProcessMemoryForYldb() {
    int total_patched = 0;
    constexpr size_t kChunkBytes = 4 * 1024 * 1024;
    static std::vector<uint8_t> scan_buf(kChunkBytes);
    HANDLE self = GetCurrentProcess();

    uintptr_t addr = 0x10000;
    MEMORY_BASIC_INFORMATION mbi{};
    while (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) != 0) {
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= addr) break;
        addr = next;

        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE) continue;
        // Require exact PAGE_READWRITE so PAGE_GUARD stack guard pages are never touched
        if (mbi.Protect != PAGE_READWRITE) continue;
        if (mbi.RegionSize < 0x400 || mbi.RegionSize > 512ULL * 1024 * 1024) continue;

        uint8_t* base = reinterpret_cast<uint8_t*>(mbi.BaseAddress);
        size_t sz = mbi.RegionSize;

        for (size_t chunk_off = 0; chunk_off < sz; chunk_off += kChunkBytes) {
            size_t to_read = sz - chunk_off;
            if (to_read > kChunkBytes) to_read = kChunkBytes;

            SIZE_T bytes_read = 0;
            BOOL ok = ReadProcessMemory(self, base + chunk_off, scan_buf.data(), to_read, &bytes_read);
            // RAGE 9 YLDB allocations are 0x800-aligned; ReadProcessMemory avoids first-chance AVs
            for (size_t pos = 0; pos + 0x60 <= bytes_read; pos += 0x800) {
                if (*reinterpret_cast<const uint32_t*>(scan_buf.data() + pos + 0x10) == 0x50524430u) {
                    size_t yldb_off = chunk_off + pos;
                    total_patched += TryPatchYldbSafe(base + yldb_off, sz - yldb_off);
                }
            }
            if (!ok) {
                break;  // Region was concurrently decommitted or changed protection
            }
        }
    }
    return total_patched;
}

static void CheckHotReload() {
    if (!g_cfg.hot_reload) return;

    bool hotkey = (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                  (GetAsyncKeyState(VK_SHIFT) & 0x8000) &&
                  (GetAsyncKeyState(VK_F9) & 0x8000);

    FILETIME ft{};
    bool changed = false;
    if (!g_db.source_path.empty()) {
        if (GetFileWriteTime(g_db.source_path, ft)) {
            changed = (ft.dwLowDateTime != g_db.last_write_time.dwLowDateTime ||
                       ft.dwHighDateTime != g_db.last_write_time.dwHighDateTime);
        }
    } else {
        std::string discovered = ResolveDatabasePath();
        changed = !discovered.empty();
    }

    if (hotkey || changed) {
        LoadIniConfig();
        std::string next_path = ResolveDatabasePath();
        if (!next_path.empty()) {
            LogMsg("[gta6_loc] Hot-reload triggered (%s) -> %s", hotkey ? "hotkey" : "file change", next_path.c_str());
            LoadDatabaseFromPath(next_path);
        }
    }
}

DWORD WINAPI WorkerThread(LPVOID) {
    LoadIniConfig();
    LogMsg("[gta6_loc] === GTA 6 Universal Localization Mod v2.0 started (PID=%lu) ===", GetCurrentProcessId());
    std::string db_path = ResolveDatabasePath();
    if (db_path.empty()) {
        LogMsg("[gta6_loc] No *.locdb database found in %s", g_dll_dir.c_str());
    } else if (!LoadDatabaseFromPath(db_path)) {
        LogMsg("[gta6_loc] Waiting for database file at %s ...", db_path.c_str());
    }

    int pass = 0;
    while (true) {
        DWORD wait_ms = (pass == 0) ? 1500 : 150;
        if (WaitForSingleObject(g_stop_event, wait_ms) == WAIT_OBJECT_0) {
            break;
        }
        if ((pass % 5) == 0) {
            CheckHotReload();
        }
        if (!g_db.globals.empty() || !g_db.overrides.empty()) {
            int n = ScanProcessMemoryForYldb();
            if (n > 0) {
                LogMsg("[gta6_loc] Pass #%d: patched %d strings in RAM", pass, n);
            }
        }
        pass++;
    }
    LogMsg("[gta6_loc] Clean shutdown.");
    return 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        InitPaths(hModule);
        g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_worker_thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_stop_event) {
            SetEvent(g_stop_event);
        }
        if (lpvReserved == nullptr && g_worker_thread) {
            WaitForSingleObject(g_worker_thread, 1000);
        }
        if (g_worker_thread) {
            CloseHandle(g_worker_thread);
            g_worker_thread = nullptr;
        }
        if (g_stop_event) {
            CloseHandle(g_stop_event);
            g_stop_event = nullptr;
        }
    }
    return TRUE;
}

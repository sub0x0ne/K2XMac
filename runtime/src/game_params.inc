// ---- cellGame parameters, read from the disc's own PARAM.SFO (little-endian index, key table, data table)
bool sfo_parse(const std::vector<u8>& d, const char* key, std::vector<u8>& out) {
    auto u = [&](size_t o) -> u32 { u32 v = 0; if (o + 4 <= d.size()) memcpy(&v, &d[o], 4); return v; };
    if (d.size() < 20 || u(0) != 0x46535000) return false;
    u32 keys = u(8), data = u(12), n = u(16);
    for (u32 i = 0; i < n && 20 + (i + 1) * 16ull <= d.size(); i++) {
        size_t e = 20 + i * 16, k = keys + (u(e) & 0xFFFF), v = (size_t)data + u(e + 12), len = u(e + 4);
        if (k >= d.size() || v + len > d.size() || strnlen((char*)&d[k], d.size() - k) == d.size() - k) continue;
        if (!strcmp((char*)&d[k], key)) { out.assign(d.begin() + v, d.begin() + v + len); return true; }
    }
    return false;
}
// The update's PARAM.SFO first (APP_VER 01.29), as the console reads a patched game's; then the disc's
static bool sfo_find(const char* key, std::vector<u8>& out) { std::vector<u8> d; return (!update_root.empty() && read_file(update_root / "PARAM.SFO", d) && sfo_parse(d, key, out)) || (!disc_root.empty() && read_file(disc_root / "PS3_GAME/PARAM.SFO", d) && sfo_parse(d, key, out)); }
static std::string sfo_string(const fs::path& sfo, const char* key) { std::vector<u8> d, v; if (!read_file(sfo, d) || !sfo_parse(d, key, v) || v.empty()) return {}; return std::string((const char*)v.data(), strnlen((const char*)v.data(), v.size())); }
HLE(cellGameGetParamString) { // (id, buffer, size)
    const char* k; u32 id = A32(0);
    switch (id) { case 0: k = "TITLE"; break; case 100: k = "TITLE_ID"; break; case 101: k = "VERSION"; break; case 105: k = "PS3_SYSTEM_VER"; break; case 106: k = "APP_VER"; break;
    default: if (id >= 1 && id <= 20) { k = "TITLE"; break; } RET(0x8002CB07); }
    std::vector<u8> v; if (!sfo_find(k, v)) RET(0x8002CB04); v.push_back(0);
    if (!A32(1) || !A32(2)) RET(0x8002CB07);
    snprintf((char*)P(A(1)), A32(2), "%s", (char*)v.data()); kz_log("game param %s = %s", k, (char*)P(A(1))); RET(OK);
}
HLE(cellGameGetParamInt) { // (id, value*)
    const char* k = A32(0) == 102 ? "PARENTAL_LEVEL" : A32(0) == 103 ? "RESOLUTION" : A32(0) == 104 ? "SOUND_FORMAT" : nullptr; if (!k) RET(0x8002CB07);
    std::vector<u8> v; u32 x; if (!sfo_find(k, v) || v.size() < 4) RET(0x8002CB04); memcpy(&x, v.data(), 4); st32(P(A(1)), x); RET(OK);
}

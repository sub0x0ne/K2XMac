// Virtual in-memory PSARC overlay for faster boot to main menu on macOS:
// trims the update 1.29 intro skip lock from 18 s to 0.5 s and the autosave
// notice from 5 s to 2 s without modifying any user disc files on disk.
#pragma once
#include "../runtime.h"
#include <filesystem>
#include <string>
#include <vector>

struct ArchiveOverlay {
    u64 size = 0;                     // original archive size on disk
    std::vector<u8> head, tail;       // replacement TOC header and appended entries
    u64 total() const { return size + tail.size(); }
    bool touches(u64 at, u64 n) const { return at < head.size() || at + n > size; }
    void apply(u64 at, u8* out, u64 n) const;
};

const ArchiveOverlay* fast_boot_overlay(const std::filesystem::path& file);
bool fast_boot_hides(const char* name);
std::string fast_boot_version_tag(const std::filesystem::path& file);

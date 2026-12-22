#pragma once
#include "runtime.h"

struct BootImage {
    u32 opd = 0, entry = 0, tls = 0, filesz = 0, memsz = 0;
};
const char* load_image(const char* path, BootImage& image);
void boot_args(GuestThread& thread, const BootImage& image);
u32 report_imports();

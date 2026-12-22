// Native AppKit launcher dialog for K2XMac.
#include "launcher.h"
#import <Cocoa/Cocoa.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mach-o/dyld.h>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Minimal PS3 PARAM.SFO string lookup (for showing detected title ID / version).
std::string sfo_lookup(const fs::path& path, const char* key) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f || f.tellg() < 20) return {};
    std::vector<uint8_t> d(static_cast<size_t>(f.tellg()));
    if (!f.seekg(0) || !f.read(reinterpret_cast<char*>(d.data()), d.size())) return {};
    if (d.size() < 20 || std::memcmp(d.data(), "\0PSF", 4) != 0) return {};
    auto rd32 = [&](size_t o) -> uint32_t {
        uint32_t v; std::memcpy(&v, &d[o], 4); return v;
    };
    auto rd16 = [&](size_t o) -> uint16_t {
        uint16_t v; std::memcpy(&v, &d[o], 2); return v;
    };
    const uint32_t key_off = rd32(8), data_off = rd32(12), count = rd32(16);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t e = 20 + size_t(i) * 16;
        if (e + 16 > d.size()) break;
        const size_t ko = key_off + rd16(e);
        const size_t vo = data_off + rd32(e + 12);
        const uint32_t len = rd32(e + 4);
        if (ko >= d.size() || vo + len > d.size()) continue;
        const char* name = reinterpret_cast<const char*>(&d[ko]);
        if (std::strncmp(name, key, d.size() - ko) == 0) {
            std::string val(reinterpret_cast<const char*>(&d[vo]), len);
            while (!val.empty() && val.back() == '\0') val.pop_back();
            return val;
        }
    }
    return {};
}

fs::path executable_dir() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return fs::current_path();
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(buf.c_str()), ec);
    return ec ? fs::path(buf.c_str()).parent_path() : p.parent_path();
}

fs::path app_support_dir() {
    const char* home = std::getenv("HOME");
    fs::path base = home && *home ? fs::path(home) / "Library/Application Support/K2XMac"
                                  : fs::current_path() / ".k2xmac";
    std::error_code ec;
    fs::create_directories(base, ec);
    return base;
}

fs::path config_file_path() {
    return app_support_dir() / "launcher.conf";
}

fs::path normalize_disc_dir(const std::string& raw) {
    if (raw.empty()) return {};
    fs::path p(trim(raw));
    if (p.filename() == "PS3_GAME" && fs::exists(p / "PARAM.SFO")) return p.parent_path();
    if (p.filename() == "USRDIR" && p.parent_path().filename() == "PS3_GAME") return p.parent_path().parent_path();
    return p;
}

fs::path normalize_update_dir(const std::string& raw) {
    if (raw.empty()) return {};
    fs::path p(trim(raw));
    if (p.filename() == "USRDIR" && fs::exists(p.parent_path() / "PARAM.SFO")) return p.parent_path();
    if (p.filename() == "EBOOT.elf" && p.parent_path().filename() == "USRDIR") return p.parent_path().parent_path();
    return p;
}

// Search build/ sibling directories (e.g. build/bcus98116), App Support, or bundle paths.
fs::path find_title_build_dir(const std::string& title_id) {
    const std::string id_low = to_lower(title_id.empty() ? "bcus98116" : title_id);
    const fs::path exe = executable_dir();
    const fs::path support = app_support_dir() / id_low;
    std::vector<fs::path> roots = {
        exe.parent_path() / id_low,                             // build/gpu-arm64 -> build/<id>
        exe.parent_path().parent_path().parent_path().parent_path() / id_low, // build/dist/K2XMac.app/Contents/MacOS -> build/<id>
        fs::current_path() / "build" / id_low,
        support,
        exe / id_low,
    };
    for (const auto& r : roots) {
        std::error_code ec;
        if (fs::exists(r / "native/libkz_module.dylib", ec) || fs::exists(r / "libkz_module.dylib", ec)) return r;
    }
    return support;
}

fs::path find_module_path(const MacLauncherChoice& c, const fs::path& title_build) {
    std::error_code ec;
    if (const char* env = std::getenv("KZ_GAME_MODULE"); env && *env) return fs::path(env);
    if (!c.module_path.empty() && fs::exists(c.module_path, ec)) return fs::path(c.module_path);
    const fs::path exe = executable_dir();
    std::vector<fs::path> candidates = {
        title_build / "native/libkz_module.dylib",
        title_build / "libkz_module.dylib",
        exe / "libkz_module.dylib",
        exe.parent_path() / "Resources/libkz_module.dylib",
    };
    for (const auto& p : candidates) {
        if (fs::exists(p, ec)) return p;
    }
    return title_build / "native/libkz_module.dylib";
}

void load_config(MacLauncherChoice& c) {
    if (const char* d = std::getenv("KZ_DISC"); d && *d) c.disc_dir = d;
    if (const char* u = std::getenv("KZ_UPDATE"); u && *u) c.update_dir = u;

    std::ifstream f(config_file_path());
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(line.substr(0, eq));
        const std::string v = trim(line.substr(eq + 1));
        if (k == "height") {
            const int h = std::atoi(v.c_str());
            if (h == 720 || h == 1080 || h == 1440 || h == 2160) c.height = h;
        } else if (k == "fps") {
            const int fps = std::atoi(v.c_str());
            if (fps == 30 || fps == 60 || fps == 120 || fps == -1) c.fps = fps;
        } else if (k == "vsync") {
            c.vsync = (v != "0");
        } else if (k == "perf_monitor") {
            c.perf_monitor = (v != "0");
        } else if (k == "disc_dir") {
            c.disc_dir = v;
        } else if (k == "update_dir") {
            c.update_dir = v;
        } else if (k == "module_path") {
            c.module_path = v;
        }
    }
}

void save_config(const MacLauncherChoice& c) {
    std::ofstream f(config_file_path(), std::ios::trunc);
    if (!f) return;
    f << "height=" << c.height << "\n"
      << "fps=" << c.fps << "\n"
      << "vsync=" << (c.vsync ? 1 : 0) << "\n"
      << "perf_monitor=" << (c.perf_monitor ? 1 : 0) << "\n"
      << "disc_dir=" << c.disc_dir << "\n"
      << "update_dir=" << c.update_dir << "\n"
      << "module_path=" << c.module_path << "\n";
}

} // namespace

@interface K2XLauncherController : NSObject <NSWindowDelegate, NSTextFieldDelegate>
@property(strong) NSWindow* window;
@property(strong) NSPopUpButton* resolutionPopup;
@property(strong) NSPopUpButton* fpsPopup;
@property(strong) NSButton* vsyncCheck;
@property(strong) NSButton* perfCheck;
@property(strong) NSTextField* discField;
@property(strong) NSTextField* discStatus;
@property(strong) NSTextField* updateField;
@property(strong) NSTextField* updateStatus;
@property(assign) MacLauncherChoice* choice;
@end

@implementation K2XLauncherController

- (void)buildUI {
    const CGFloat W = 560, H = 486;
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"Killzone 2 — K2XMac Launcher";
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;

    NSView* root = self.window.contentView;

    // Header
    NSTextField* title = [NSTextField labelWithString:@"Killzone 2"];
    title.font = [NSFont systemFontOfSize:20 weight:NSFontWeightBold];
    title.frame = NSMakeRect(20, H - 44, W - 40, 26);
    [root addSubview:title];

    NSTextField* subtitle = [NSTextField labelWithString:@"K2XMac · Native Apple Silicon Port"];
    subtitle.font = [NSFont systemFontOfSize:12 weight:NSFontWeightRegular];
    subtitle.textColor = NSColor.secondaryLabelColor;
    subtitle.frame = NSMakeRect(20, H - 64, W - 40, 18);
    [root addSubview:subtitle];

    // ---- Video Options group ----
    NSBox* videoBox = [[NSBox alloc] initWithFrame:NSMakeRect(20, 244, W - 40, 170)];
    videoBox.title = @"Video Options";
    videoBox.titleFont = [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold];
    [root addSubview:videoBox];
    NSView* vc = videoBox.contentView;

    NSTextField* resLabel = [NSTextField labelWithString:@"Render Resolution:"];
    resLabel.alignment = NSTextAlignmentRight;
    resLabel.frame = NSMakeRect(12, 114, 145, 20);
    [vc addSubview:resLabel];

    self.resolutionPopup = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(165, 110, 220, 26) pullsDown:NO];
    [self.resolutionPopup addItemsWithTitles:@[
        @"720p (1280 × 720)",
        @"1080p (1920 × 1080)",
        @"1440p (2560 × 1440)",
        @"4K (3840 × 2160)"
    ]];
    NSInteger resIdx = 1;
    if (self.choice->height == 720) resIdx = 0;
    else if (self.choice->height == 1440) resIdx = 2;
    else if (self.choice->height == 2160) resIdx = 3;
    [self.resolutionPopup selectItemAtIndex:resIdx];
    [vc addSubview:self.resolutionPopup];

    NSTextField* fpsLabel = [NSTextField labelWithString:@"Frame Cap:"];
    fpsLabel.alignment = NSTextAlignmentRight;
    fpsLabel.frame = NSMakeRect(12, 78, 145, 20);
    [vc addSubview:fpsLabel];

    self.fpsPopup = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(165, 74, 220, 26) pullsDown:NO];
    [self.fpsPopup addItemsWithTitles:@[
        @"30 fps",
        @"60 fps",
        @"120 fps",
        @"Unlocked"
    ]];
    NSInteger fpsIdx = 1;
    if (self.choice->fps == 30) fpsIdx = 0;
    else if (self.choice->fps == 120) fpsIdx = 2;
    else if (self.choice->fps == -1) fpsIdx = 3;
    [self.fpsPopup selectItemAtIndex:fpsIdx];
    [vc addSubview:self.fpsPopup];

    self.vsyncCheck = [NSButton checkboxWithTitle:@"Enable V-Sync" target:nil action:nil];
    self.vsyncCheck.frame = NSMakeRect(165, 44, 240, 20);
    self.vsyncCheck.state = self.choice->vsync ? NSControlStateValueOn : NSControlStateValueOff;
    [vc addSubview:self.vsyncCheck];

    self.perfCheck = [NSButton checkboxWithTitle:@"Display Performance Monitor (FPS & Frame Time)" target:nil action:nil];
    self.perfCheck.frame = NSMakeRect(165, 20, 330, 20);
    self.perfCheck.state = self.choice->perf_monitor ? NSControlStateValueOn : NSControlStateValueOff;
    [vc addSubview:self.perfCheck];

    NSTextField* fmvNote = [NSTextField labelWithString:@"Pre-rendered cinematics remain locked to 30 fps."];
    fmvNote.font = [NSFont systemFontOfSize:10.5];
    fmvNote.textColor = NSColor.secondaryLabelColor;
    fmvNote.frame = NSMakeRect(165, 2, 330, 15);
    [vc addSubview:fmvNote];

    // ---- Game group ----
    NSBox* gameBox = [[NSBox alloc] initWithFrame:NSMakeRect(20, 66, W - 40, 166)];
    gameBox.title = @"Game";
    gameBox.titleFont = [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold];
    [root addSubview:gameBox];
    NSView* gc = gameBox.contentView;

    NSTextField* discLabel = [NSTextField labelWithString:@"Game Disc Folder:"];
    discLabel.font = [NSFont systemFontOfSize:12 weight:NSFontWeightMedium];
    discLabel.frame = NSMakeRect(14, 122, 200, 18);
    [gc addSubview:discLabel];

    self.discField = [[NSTextField alloc] initWithFrame:NSMakeRect(14, 96, 404, 23)];
    self.discField.placeholderString = @"/path/to/Killzone2 [BCUS98116]";
    self.discField.stringValue = [NSString stringWithUTF8String:self.choice->disc_dir.c_str()];
    self.discField.delegate = self;
    [gc addSubview:self.discField];

    NSButton* discBrowse = [NSButton buttonWithTitle:@"Browse…" target:self action:@selector(browseDisc:)];
    discBrowse.frame = NSMakeRect(424, 92, 82, 30);
    [gc addSubview:discBrowse];

    self.discStatus = [NSTextField labelWithString:@""];
    self.discStatus.font = [NSFont systemFontOfSize:11];
    self.discStatus.frame = NSMakeRect(14, 76, 490, 16);
    [gc addSubview:self.discStatus];

    NSTextField* updateLabel = [NSTextField labelWithString:@"Update Folder (Optional):"];
    updateLabel.font = [NSFont systemFontOfSize:12 weight:NSFontWeightMedium];
    updateLabel.frame = NSMakeRect(14, 52, 220, 18);
    [gc addSubview:updateLabel];

    self.updateField = [[NSTextField alloc] initWithFrame:NSMakeRect(14, 26, 354, 23)];
    self.updateField.placeholderString = @"/path/to/Updates (contains USRDIR/EBOOT.elf)";
    self.updateField.stringValue = [NSString stringWithUTF8String:self.choice->update_dir.c_str()];
    self.updateField.delegate = self;
    [gc addSubview:self.updateField];

    NSButton* updateBrowse = [NSButton buttonWithTitle:@"Browse…" target:self action:@selector(browseUpdate:)];
    updateBrowse.frame = NSMakeRect(374, 22, 82, 30);
    [gc addSubview:updateBrowse];

    NSButton* updateClear = [NSButton buttonWithTitle:@"Clear" target:self action:@selector(clearUpdate:)];
    updateClear.frame = NSMakeRect(458, 22, 52, 30);
    [gc addSubview:updateClear];

    self.updateStatus = [NSTextField labelWithString:@""];
    self.updateStatus.font = [NSFont systemFontOfSize:11];
    self.updateStatus.frame = NSMakeRect(14, 6, 490, 16);
    [gc addSubview:self.updateStatus];

    // ---- Bottom buttons ----
    NSButton* exitBtn = [NSButton buttonWithTitle:@"Exit" target:self action:@selector(onExit:)];
    exitBtn.keyEquivalent = @"\033"; // Escape
    exitBtn.frame = NSMakeRect(W - 216, 18, 92, 32);
    [root addSubview:exitBtn];

    NSButton* launchBtn = [NSButton buttonWithTitle:@"Launch" target:self action:@selector(onLaunch:)];
    launchBtn.keyEquivalent = @"\r"; // Return
    launchBtn.bezelStyle = NSBezelStyleRounded;
    if (@available(macOS 11.0, *)) {
        launchBtn.hasDestructiveAction = NO;
    }
    launchBtn.frame = NSMakeRect(W - 116, 18, 96, 32);
    [root addSubview:launchBtn];

    [self refreshStatus];
    [self.window center];
}

- (void)refreshStatus {
    std::error_code ec;
    const fs::path disc = normalize_disc_dir(self.discField.stringValue.UTF8String);
    if (disc.empty()) {
        self.discStatus.stringValue = @"Select the folder containing PS3_GAME/";
        self.discStatus.textColor = NSColor.secondaryLabelColor;
    } else if (fs::exists(disc / "PS3_GAME/PARAM.SFO", ec)) {
        const std::string id = sfo_lookup(disc / "PS3_GAME/PARAM.SFO", "TITLE_ID");
        const std::string ver = sfo_lookup(disc / "PS3_GAME/PARAM.SFO", "VERSION");
        std::string msg = "Detected disc";
        if (!id.empty()) msg += ": " + id;
        if (!ver.empty()) msg += " (v" + ver + ")";
        self.discStatus.stringValue = [NSString stringWithUTF8String:msg.c_str()];
        self.discStatus.textColor = NSColor.systemGreenColor;
    } else {
        self.discStatus.stringValue = @"PS3_GAME/PARAM.SFO not found in selected folder";
        self.discStatus.textColor = NSColor.systemRedColor;
    }

    const fs::path upd = normalize_update_dir(self.updateField.stringValue.UTF8String);
    if (upd.empty()) {
        self.updateStatus.stringValue = @"Leave empty to boot directly from the disc EBOOT.elf";
        self.updateStatus.textColor = NSColor.secondaryLabelColor;
    } else if (fs::exists(upd / "USRDIR/EBOOT.elf", ec)) {
        const std::string id = sfo_lookup(upd / "PARAM.SFO", "TITLE_ID");
        const std::string ver = sfo_lookup(upd / "PARAM.SFO", "APP_VER");
        std::string msg = "Detected update";
        if (!ver.empty()) msg += " " + ver;
        if (!id.empty()) msg += " (" + id + ")";
        self.updateStatus.stringValue = [NSString stringWithUTF8String:msg.c_str()];
        self.updateStatus.textColor = NSColor.systemGreenColor;
    } else {
        self.updateStatus.stringValue = @"USRDIR/EBOOT.elf not found in selected update folder";
        self.updateStatus.textColor = NSColor.systemRedColor;
    }
}

- (void)controlTextDidChange:(NSNotification*)note {
    [self refreshStatus];
}

- (void)browseFolderInto:(NSTextField*)field title:(NSString*)title {
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.title = title;
    panel.canChooseFiles = NO;
    panel.canChooseDirectories = YES;
    panel.allowsMultipleSelection = NO;
    NSString* cur = field.stringValue;
    if (cur.length > 0) {
        panel.directoryURL = [NSURL fileURLWithPath:cur isDirectory:YES];
    }
    if ([panel runModal] == NSModalResponseOK && panel.URL) {
        field.stringValue = panel.URL.path;
        [self refreshStatus];
    }
}

- (void)browseDisc:(id)sender {
    [self browseFolderInto:self.discField title:@"Select Killzone 2 Game Disc Folder"];
}

- (void)browseUpdate:(id)sender {
    [self browseFolderInto:self.updateField title:@"Select Killzone 2 Update Folder"];
}

- (void)clearUpdate:(id)sender {
    self.updateField.stringValue = @"";
    [self refreshStatus];
}

- (void)showAlert:(NSString*)title message:(NSString*)message {
    NSAlert* alert = [NSAlert new];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = title;
    alert.informativeText = message;
    [alert addButtonWithTitle:@"OK"];
    [alert runModal];
}

- (void)onLaunch:(id)sender {
    static const int heights[] = { 720, 1080, 1440, 2160 };
    static const int fps_vals[] = { 30, 60, 120, -1 };

    const NSInteger ri = self.resolutionPopup.indexOfSelectedItem;
    const NSInteger fi = self.fpsPopup.indexOfSelectedItem;
    self.choice->height = (ri >= 0 && ri < 4) ? heights[ri] : 1080;
    self.choice->fps = (fi >= 0 && fi < 4) ? fps_vals[fi] : 60;
    self.choice->vsync = (self.vsyncCheck.state == NSControlStateValueOn);
    self.choice->perf_monitor = (self.perfCheck.state == NSControlStateValueOn);

    const fs::path disc = normalize_disc_dir(self.discField.stringValue.UTF8String);
    const fs::path upd = normalize_update_dir(self.updateField.stringValue.UTF8String);

    std::error_code ec;
    if (disc.empty() || !fs::exists(disc / "PS3_GAME/PARAM.SFO", ec)) {
        [self showAlert:@"Game Disc Folder Required"
                message:@"Please select a valid Killzone 2 disc folder containing PS3_GAME/PARAM.SFO."];
        return;
    }

    fs::path eboot;
    if (!upd.empty()) {
        eboot = upd / "USRDIR/EBOOT.elf";
        if (!fs::exists(eboot, ec)) {
            [self showAlert:@"Update EBOOT.elf Not Found"
                    message:[NSString stringWithFormat:@"Could not find decrypted EBOOT.elf at:\n%s", eboot.c_str()]];
            return;
        }
    } else {
        eboot = disc / "PS3_GAME/USRDIR/EBOOT.elf";
        if (!fs::exists(eboot, ec)) {
            [self showAlert:@"Disc EBOOT.elf Not Found"
                    message:[NSString stringWithFormat:@"Could not find decrypted EBOOT.elf at:\n%s", eboot.c_str()]];
            return;
        }
    }

    const std::string title_id = sfo_lookup(disc / "PS3_GAME/PARAM.SFO", "TITLE_ID");
    const fs::path title_build = find_title_build_dir(title_id);
    fs::path module = find_module_path(*self.choice, title_build);
    if (!fs::exists(module, ec)) {
        NSAlert* alert = [NSAlert new];
        alert.alertStyle = NSAlertStyleWarning;
        alert.messageText = @"Recompiled Game Module Not Found";
        alert.informativeText = [NSString stringWithFormat:@"Could not find libkz_module.dylib automatically.\n\nLocate your compiled libkz_module.dylib to continue, or build it from your copy of Killzone 2 (see docs/MACOS.md)."];
        [alert addButtonWithTitle:@"Locate libkz_module.dylib…"];
        [alert addButtonWithTitle:@"Cancel"];
        if ([alert runModal] != NSAlertFirstButtonReturn) return;
        NSOpenPanel* panel = [NSOpenPanel openPanel];
        panel.title = @"Locate libkz_module.dylib";
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = NO;
        panel.allowsMultipleSelection = NO;
        if ([panel runModal] != NSModalResponseOK || !panel.URL) return;
        module = fs::path(panel.URL.path.UTF8String);
        if (!fs::exists(module, ec)) return;
    }

    const fs::path module_root = module.parent_path().filename() == "native"
        ? module.parent_path().parent_path()
        : title_build;

    self.choice->disc_dir = disc.string();
    self.choice->update_dir = upd.string();
    self.choice->eboot_path = eboot.string();
    self.choice->module_path = module.string();

    if (const char* u = std::getenv("KZ_USER"); u && *u) {
        self.choice->user_dir = u;
    } else if (fs::exists(module_root / "window-user", ec)) {
        self.choice->user_dir = (module_root / "window-user").string();
    } else if (fs::exists(title_build / "window-user", ec)) {
        self.choice->user_dir = (title_build / "window-user").string();
    } else {
        self.choice->user_dir = (app_support_dir() / to_lower(title_id.empty() ? "bcus98116" : title_id) / "user").string();
    }

    if (const char* gc = std::getenv("KZ_GPU_CACHE"); gc && *gc) {
        self.choice->gpu_cache_dir = gc;
    } else if (fs::exists(module_root / "gpu-cache", ec)) {
        self.choice->gpu_cache_dir = (module_root / "gpu-cache").string();
    } else if (fs::exists(title_build / "gpu-cache", ec)) {
        self.choice->gpu_cache_dir = (title_build / "gpu-cache").string();
    } else {
        self.choice->gpu_cache_dir = (app_support_dir() / to_lower(title_id.empty() ? "bcus98116" : title_id) / "gpu-cache").string();
    }

    if (const char* pr = std::getenv("KZ_PROGRAMS"); pr && *pr) {
        self.choice->programs_path = pr;
    } else if (fs::exists(module_root / "shaders/programs.bin", ec)) {
        self.choice->programs_path = (module_root / "shaders/programs.bin").string();
    } else if (fs::exists(title_build / "shaders/programs.bin", ec)) {
        self.choice->programs_path = (title_build / "shaders/programs.bin").string();
    }

    save_config(*self.choice);
    self.choice->launch = true;
    [self.window orderOut:nil];
    [NSApp stopModalWithCode:NSModalResponseOK];
}

- (void)onExit:(id)sender {
    self.choice->launch = false;
    [self.window orderOut:nil];
    [NSApp stopModalWithCode:NSModalResponseCancel];
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    [self onExit:sender];
    return NO;
}

@end

static void install_basic_menus() {
    if (NSApp.mainMenu) return;
    NSMenu* menubar = [NSMenu new];
    NSMenuItem* appItem = [NSMenuItem new];
    [menubar addItem:appItem];
    NSMenu* appMenu = [NSMenu new];
    [appMenu addItemWithTitle:@"Quit K2XMac" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;

    NSMenuItem* editItem = [NSMenuItem new];
    [menubar addItem:editItem];
    NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
    [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = editMenu;
    NSApp.mainMenu = menubar;
}

MacLauncherChoice run_mac_launcher() {
    MacLauncherChoice choice;
    load_config(choice);
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        install_basic_menus();
        K2XLauncherController* ctrl = [K2XLauncherController new];
        ctrl.choice = &choice;
        [ctrl buildUI];
        [ctrl.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [NSApp runModalForWindow:ctrl.window];
        ctrl.window.delegate = nil;
        [ctrl.window close];
    }
    return choice;
}

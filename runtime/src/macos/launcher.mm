// Native AppKit launcher and first-run build progress dialog for K2XMac.
#include "launcher.h"
#include "game_builder.h"
#import <Cocoa/Cocoa.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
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
      << "update_dir=" << c.update_dir << "\n";
}

NSString* stage_heading(MacBuildStage st) {
    switch (st) {
    case MacBuildStage::checking:           return @"Preparing First-Run Setup…";
    case MacBuildStage::ppu:                return @"Step 1 of 3 — Recompiling PPU Code";
    case MacBuildStage::spu:                return @"Step 1 of 3 — Recompiling SPU Programs";
    case MacBuildStage::compile:            return @"Step 1 of 3 — Compiling Native Game Module";
    case MacBuildStage::link:               return @"Step 1 of 3 — Linking libkz_module.dylib";
    case MacBuildStage::extract_shaders:    return @"Step 2 of 3 — Extracting Game Shaders";
    case MacBuildStage::precompile_shaders: return @"Step 3 of 3 — Precompiling Metal Shaders";
    case MacBuildStage::done:               return @"Build Complete";
    case MacBuildStage::cancelled:          return @"Cancelling…";
    default:                                return @"Preparing Killzone 2…";
    }
}

} // namespace

// ---- Native modal progress window for first-run compilation & shader precompile ----
@interface K2XBuildProgressController : NSObject <NSWindowDelegate>
@property(strong) NSWindow* window;
@property(strong) NSTextField* headingLabel;
@property(strong) NSTextField* detailLabel;
@property(strong) NSTextField* countLabel;
@property(strong) NSProgressIndicator* progressBar;
@property(strong) NSButton* cancelButton;
@property(strong) NSTimer* timer;
@property(assign) MacBuildState* state;
@property(assign) std::chrono::steady_clock::time_point started;
@end

@implementation K2XBuildProgressController

- (BOOL)runModalWithSpec:(const MacBuildSpec&)spec state:(MacBuildState&)state {
    self.state = &state;
    self.started = std::chrono::steady_clock::now();

    const CGFloat W = 480, H = 196;
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"K2XMac — First-Run Setup";
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;

    NSView* root = self.window.contentView;

    self.headingLabel = [NSTextField labelWithString:@"Preparing First-Run Setup…"];
    self.headingLabel.font = [NSFont systemFontOfSize:14 weight:NSFontWeightSemibold];
    self.headingLabel.frame = NSMakeRect(20, H - 42, W - 40, 22);
    [root addSubview:self.headingLabel];

    self.detailLabel = [NSTextField labelWithString:@"Checking toolchain…"];
    self.detailLabel.font = [NSFont systemFontOfSize:12];
    self.detailLabel.textColor = NSColor.secondaryLabelColor;
    self.detailLabel.frame = NSMakeRect(20, H - 64, W - 40, 18);
    [root addSubview:self.detailLabel];

    self.progressBar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(20, H - 96, W - 40, 20)];
    self.progressBar.style = NSProgressIndicatorStyleBar;
    self.progressBar.indeterminate = YES;
    [self.progressBar startAnimation:nil];
    [root addSubview:self.progressBar];

    self.countLabel = [NSTextField labelWithString:@"Elapsed: 0:00"];
    self.countLabel.font = [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular];
    self.countLabel.textColor = NSColor.secondaryLabelColor;
    self.countLabel.frame = NSMakeRect(20, H - 120, W - 40, 16);
    [root addSubview:self.countLabel];

    NSString* cacheNote = [NSString stringWithFormat:@"Cached once in ~/Library/Application Support/K2XMac/%s/",
                           to_lower(spec.title_id.empty() ? "bcus98116" : spec.title_id).c_str()];
    NSTextField* noteLabel = [NSTextField labelWithString:cacheNote];
    noteLabel.font = [NSFont systemFontOfSize:10.5];
    noteLabel.textColor = NSColor.tertiaryLabelColor;
    noteLabel.frame = NSMakeRect(20, 22, W - 130, 16);
    [root addSubview:noteLabel];

    self.cancelButton = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(onCancel:)];
    self.cancelButton.keyEquivalent = @"\033";
    self.cancelButton.frame = NSMakeRect(W - 108, 14, 88, 30);
    [root addSubview:self.cancelButton];

    [self.window center];

    MacBuildSpec specCopy = spec;
    MacBuildState* stPtr = &state;
    std::thread worker([specCopy, stPtr] {
        mac_build_run(specCopy, *stPtr);
    });

    self.timer = [NSTimer timerWithTimeInterval:0.1 target:self selector:@selector(onTick:) userInfo:nil repeats:YES];
    [[NSRunLoop currentRunLoop] addTimer:self.timer forMode:NSModalPanelRunLoopMode];

    [self.window makeKeyAndOrderFront:nil];
    [NSApp runModalForWindow:self.window];

    [self.timer invalidate];
    self.timer = nil;
    if (worker.joinable()) worker.join();
    self.window.delegate = nil;
    [self.window orderOut:nil];
    [self.window close];

    return static_cast<MacBuildStage>(state.stage.load()) == MacBuildStage::done;
}

- (void)onTick:(NSTimer*)timer {
    const auto st = static_cast<MacBuildStage>(self.state->stage.load());
    self.headingLabel.stringValue = stage_heading(st);
    self.detailLabel.stringValue = [NSString stringWithUTF8String:self.state->get_detail().c_str()];

    const uint32_t done = self.state->done_count.load();
    const uint32_t total = self.state->total_count.load();
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - self.started).count();
    const long mins = secs / 60;
    const long rem = secs % 60;

    if (total > 0) {
        if (self.progressBar.indeterminate) {
            [self.progressBar stopAnimation:nil];
            self.progressBar.indeterminate = NO;
        }
        self.progressBar.maxValue = double(total);
        self.progressBar.doubleValue = double(done);
        const char* unit = (st == MacBuildStage::compile) ? "files"
                         : (st == MacBuildStage::extract_shaders) ? "archives"
                         : "pipelines";
        self.countLabel.stringValue = [NSString stringWithFormat:@"%u / %u %s  ·  Elapsed %ld:%02ld",
                                       done, total, unit, mins, rem];
    } else {
        if (!self.progressBar.indeterminate) {
            self.progressBar.indeterminate = YES;
            [self.progressBar startAnimation:nil];
        }
        self.countLabel.stringValue = [NSString stringWithFormat:@"Elapsed %ld:%02ld", mins, rem];
    }

    if (st == MacBuildStage::done || st == MacBuildStage::failed || st == MacBuildStage::cancelled) {
        [NSApp stopModal];
    }
}

- (void)onCancel:(id)sender {
    self.cancelButton.enabled = NO;
    self.headingLabel.stringValue = @"Cancelling…";
    self.state->request_cancel();
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    [self onCancel:sender];
    return NO;
}

@end

// ---- Main Launcher Window ----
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
@property(strong) NSButton* launchBtn;
@property(strong) NSButton* rebuildBtn;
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
    self.rebuildBtn = [NSButton buttonWithTitle:@"Rebuild Cache…" target:self action:@selector(onRebuild:)];
    self.rebuildBtn.frame = NSMakeRect(20, 18, 134, 32);
    [root addSubview:self.rebuildBtn];

    NSButton* exitBtn = [NSButton buttonWithTitle:@"Exit" target:self action:@selector(onExit:)];
    exitBtn.keyEquivalent = @"\033";
    exitBtn.frame = NSMakeRect(W - 246, 18, 92, 32);
    [root addSubview:exitBtn];

    self.launchBtn = [NSButton buttonWithTitle:@"Launch" target:self action:@selector(onLaunch:)];
    self.launchBtn.keyEquivalent = @"\r";
    self.launchBtn.bezelStyle = NSBezelStyleRounded;
    if (@available(macOS 11.0, *)) {
        self.launchBtn.hasDestructiveAction = NO;
    }
    self.launchBtn.frame = NSMakeRect(W - 146, 18, 126, 32);
    [root addSubview:self.launchBtn];

    [self refreshStatus];
    [self.window center];
}

- (BOOL)makeBuildSpec:(MacBuildSpec&)spec showErrors:(BOOL)showErrors {
    std::error_code ec;
    const fs::path disc = normalize_disc_dir(self.discField.stringValue.UTF8String);
    const fs::path upd = normalize_update_dir(self.updateField.stringValue.UTF8String);

    if (disc.empty() || !fs::exists(disc / "PS3_GAME/PARAM.SFO", ec)) {
        if (showErrors) {
            [self showAlert:@"Game Disc Folder Required"
                    message:@"Please select a valid Killzone 2 disc folder containing PS3_GAME/PARAM.SFO."];
        }
        return NO;
    }

    fs::path eboot;
    std::string app_ver;
    if (!upd.empty()) {
        eboot = upd / "USRDIR/EBOOT.elf";
        if (!fs::exists(eboot, ec)) {
            if (showErrors) {
                [self showAlert:@"Update EBOOT.elf Not Found"
                        message:[NSString stringWithFormat:@"Could not find decrypted EBOOT.elf at:\n%s", eboot.c_str()]];
            }
            return NO;
        }
        app_ver = sfo_lookup(upd / "PARAM.SFO", "APP_VER");
    } else {
        eboot = disc / "PS3_GAME/USRDIR/EBOOT.elf";
        if (!fs::exists(eboot, ec)) {
            if (showErrors) {
                [self showAlert:@"Disc EBOOT.elf Not Found"
                        message:[NSString stringWithFormat:@"Could not find decrypted EBOOT.elf at:\n%s", eboot.c_str()]];
            }
            return NO;
        }
    }

    const std::string title_id = sfo_lookup(disc / "PS3_GAME/PARAM.SFO", "TITLE_ID");
    const std::string id_low = to_lower(title_id.empty() ? "bcus98116" : title_id);

    spec.disc_dir = disc.string();
    spec.update_dir = upd.string();
    spec.eboot_path = eboot.string();
    spec.title_id = title_id.empty() ? "BCUS98116" : title_id;
    spec.app_ver = app_ver;
    spec.output_root = (app_support_dir() / id_low).string();
    return YES;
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

    MacBuildSpec spec;
    if ([self makeBuildSpec:spec showErrors:NO] && !std::getenv("KZ_GAME_MODULE")) {
        const bool needed = mac_build_needed(spec);
        self.launchBtn.title = needed ? @"Build & Launch" : @"Launch";
        self.rebuildBtn.enabled = !needed;
    } else {
        self.launchBtn.title = @"Launch";
        self.rebuildBtn.enabled = NO;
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

- (BOOL)runFirstRunBuild:(MacBuildSpec&)spec {
    MacBuildState state;
    K2XBuildProgressController* prog = [K2XBuildProgressController new];
    const BOOL ok = [prog runModalWithSpec:spec state:state];
    if (ok) return YES;
    if (static_cast<MacBuildStage>(state.stage.load()) == MacBuildStage::cancelled) return NO;

    NSAlert* alert = [NSAlert new];
    alert.alertStyle = NSAlertStyleCritical;
    alert.messageText = state.missing_clt.load() ? @"Command Line Tools Required" : @"First-Run Build Failed";
    alert.informativeText = [NSString stringWithUTF8String:state.get_error().c_str()];
    if (state.missing_clt.load()) {
        [alert addButtonWithTitle:@"Install Command Line Tools"];
        [alert addButtonWithTitle:@"Cancel"];
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            NSTask* task = [NSTask new];
            task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/xcode-select"];
            task.arguments = @[@"--install"];
            [task launchAndReturnError:nil];
        }
    } else {
        [alert addButtonWithTitle:@"OK"];
        [alert runModal];
    }
    return NO;
}

- (void)onRebuild:(id)sender {
    MacBuildSpec spec;
    if (![self makeBuildSpec:spec showErrors:YES]) return;
    NSAlert* confirm = [NSAlert new];
    confirm.alertStyle = NSAlertStyleInformational;
    confirm.messageText = @"Rebuild Native Game Module & Metal Shaders?";
    confirm.informativeText = @"This will recompile libkz_module.dylib and rebuild the Metal shader cache in ~/Library/Application Support/K2XMac/. Your saves and settings will not be touched.";
    [confirm addButtonWithTitle:@"Rebuild"];
    [confirm addButtonWithTitle:@"Cancel"];
    if ([confirm runModal] != NSAlertFirstButtonReturn) return;
    spec.force_rebuild = true;
    [self runFirstRunBuild:spec];
    [self refreshStatus];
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

    MacBuildSpec spec;
    if (![self makeBuildSpec:spec showErrors:YES]) return;

    self.choice->disc_dir = spec.disc_dir;
    self.choice->update_dir = spec.update_dir;
    self.choice->eboot_path = spec.eboot_path;
    save_config(*self.choice);

    const char* env_mod = std::getenv("KZ_GAME_MODULE");
    if (env_mod && *env_mod) {
        self.choice->module_path = env_mod;
    } else {
        if (mac_build_needed(spec)) {
            if (![self runFirstRunBuild:spec]) {
                [self refreshStatus];
                return;
            }
        }
        self.choice->module_path = (fs::path(spec.output_root) / "libkz_module.dylib").string();
    }

    const fs::path out_root(spec.output_root);
    std::error_code ec;

    if (const char* u = std::getenv("KZ_USER"); u && *u) {
        self.choice->user_dir = u;
    } else {
        self.choice->user_dir = (out_root / "user").string();
        fs::create_directories(self.choice->user_dir, ec);
    }

    if (const char* gc = std::getenv("KZ_GPU_CACHE"); gc && *gc) {
        self.choice->gpu_cache_dir = gc;
    } else {
        self.choice->gpu_cache_dir = (out_root / "gpu-cache").string();
        fs::create_directories(self.choice->gpu_cache_dir, ec);
    }

    if (const char* pr = std::getenv("KZ_PROGRAMS"); pr && *pr) {
        self.choice->programs_path = pr;
    } else if (fs::exists(out_root / "shaders/programs.bin", ec)) {
        self.choice->programs_path = (out_root / "shaders/programs.bin").string();
    }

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

// update_mac.mm - Update now (F10 > Mods > Updates; 2026-12-05). The idea is NFSMW 3.0.4's "Check for updates"
// (host/update_check.cpp there, which only opened the release page) and MW 4.x's Update now; no MW 4.x code.
//
// Nothing goes online until the player presses the row. Each press moves one step:
//   check     one request to GitHub's latest-release API of Info.plist RecompReleasesRepo (package.py writes it;
//             a developer build has none, so the row is hidden) and the release's NFS-Carbon-Setup-*.dmg asset;
//   download  the DMG into ~/Library/Caches/NFS Carbon Setup/updates, checked against the SHA-256 GitHub lists for
//             the asset (no checksum = no update; the row offers the release page instead), then the Setup app is
//             copied out of it (hdiutil, read-only, not shown in Finder);
//   install   Setup starts with --update <game folder> <folder of this app> (game folder from
//             Resources/game-folder.txt, package.py) and the game quits. Setup checks, rebuilds and installs over
//             this app (package.py keeps HD UI and the button icons) and starts the game. A Setup without --update
//             (1.0.0 and older) just opens, ready to choose the folder.
// RECOMP_UPDATE_PRETEND_VERSION=x.y.z makes the app believe it is that version (testing).
#import <AppKit/AppKit.h>
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>

#include <SDL3/SDL.h>

#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

namespace {

enum State { IDLE, CHECKING, UP_TO_DATE, NEWER, DOWNLOADING, PREPARING, READY, FAILED };

std::mutex g_mu;
State g_state = IDLE;
std::string g_current, g_latest, g_page, g_asset_url, g_asset_name, g_digest, g_error;
long long g_asset_size = 0;
NSURLSessionDownloadTask *g_task = nil; // while DOWNLOADING (progress for the row)
NSString *g_setup_app = nil;            // the extracted Setup app, once READY

void say(const char *fmt, const std::string &a = "", const std::string &b = "") {
    printf("[host] update: ");
    printf(fmt, a.c_str(), b.c_str());
    printf("\n");
    fflush(stdout);
}

NSString *info_string(NSString *key) {
    id v = [[NSBundle mainBundle] objectForInfoDictionaryKey:key];
    return [v isKindOfClass:[NSString class]] ? (NSString *)v : nil;
}

std::string current_version() {
    if (const char *p = getenv("RECOMP_UPDATE_PRETEND_VERSION"); p && *p)
        return p;
    NSString *v = info_string(@"CFBundleShortVersionString");
    return v ? v.UTF8String : "0";
}

// "v1.10.0" vs "1.9.2": numbers left to right; a missing part is 0.
int compare_versions(const char *a, const char *b) {
    if (*a == 'v' || *a == 'V')
        ++a;
    if (*b == 'v' || *b == 'V')
        ++b;
    while (*a || *b) {
        const long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y)
            return x < y ? -1 : 1;
        while (*a && *a != '.')
            ++a;
        while (*b && *b != '.')
            ++b;
        if (*a == '.')
            ++a;
        if (*b == '.')
            ++b;
    }
    return 0;
}

NSString *updates_dir() {
    NSString *d = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/NFS Carbon Setup/updates"];
    [[NSFileManager defaultManager] createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil];
    return d;
}

void fail(const std::string &why) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_state = FAILED;
    g_error = why;
    g_task = nil;
    say("%s", why);
}

std::string sha256_file(NSString *path) {
    FILE *f = fopen(path.fileSystemRepresentation, "rb");
    if (!f)
        return "";
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    static unsigned char buf[1 << 20];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        CC_SHA256_Update(&c, buf, (CC_LONG)n);
    fclose(f);
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(d, &c);
    char hex[65];
    for (int i = 0; i < 32; ++i)
        snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return std::string(hex, 64);
}

int run(NSString *tool, NSArray<NSString *> *args) {
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:tool];
    t.arguments = args;
    t.standardOutput = [NSFileHandle fileHandleWithNullDevice];
    t.standardError = [NSFileHandle fileHandleWithNullDevice];
    NSError *e = nil;
    if (![t launchAndReturnError:&e])
        return -1;
    [t waitUntilExit];
    return t.terminationStatus;
}

// Background queue: the checked DMG -> the Setup app beside it.
void extract_setup(NSString *dmg) {
    NSString *dir = updates_dir();
    NSString *mount = [NSTemporaryDirectory() stringByAppendingPathComponent:@"nfsc-update-mount"];
    [[NSFileManager defaultManager] createDirectoryAtPath:mount withIntermediateDirectories:YES attributes:nil error:nil];
    if (run(@"/usr/bin/hdiutil", @[ @"attach", @"-nobrowse", @"-readonly", @"-noautoopen", @"-mountpoint", mount, dmg ]) != 0) {
        fail("could not open the downloaded disk image");
        return;
    }
    NSString *src = nil;
    for (NSString *n in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:mount error:nil])
        if ([n hasSuffix:@"Setup.app"])
            src = [mount stringByAppendingPathComponent:n];
    NSString *dst = [dir stringByAppendingPathComponent:@"Need for Speed Carbon Setup.app"];
    [[NSFileManager defaultManager] removeItemAtPath:dst error:nil];
    const int copied = src ? run(@"/usr/bin/ditto", @[ src, dst ]) : -1;
    run(@"/usr/bin/hdiutil", @[ @"detach", @"-quiet", mount ]);
    if (copied != 0) {
        fail("the disk image has no Setup app");
        return;
    }
    std::lock_guard<std::mutex> lock(g_mu);
    g_setup_app = dst;
    g_state = READY;
    say("Setup %s ready (%s)", g_latest, dst.UTF8String);
}

void downloaded(NSURL *location, NSURLResponse *response, NSError *error) {
    NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
    if (error || !location || ![http isKindOfClass:[NSHTTPURLResponse class]] || http.statusCode != 200) {
        fail(error ? std::string("download stopped: ") + error.localizedDescription.UTF8String : "download failed");
        return;
    }
    std::string name, digest;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        name = g_asset_name;
        digest = g_digest;
        g_state = PREPARING;
        g_task = nil;
    }
    NSString *dmg = [updates_dir() stringByAppendingPathComponent:[NSString stringWithUTF8String:name.c_str()]];
    [[NSFileManager defaultManager] removeItemAtPath:dmg error:nil];
    if (![[NSFileManager defaultManager] moveItemAtURL:location toURL:[NSURL fileURLWithPath:dmg] error:nil]) {
        fail("could not keep the download");
        return;
    }
    const std::string got = sha256_file(dmg);
    if (got != digest) {
        [[NSFileManager defaultManager] removeItemAtPath:dmg error:nil];
        fail("the download does not match GitHub's checksum (" + got.substr(0, 12) + "); nothing was changed");
        return;
    }
    say("%s checked (sha256 %s)", name, got.substr(0, 16));
    extract_setup(dmg);
}

void start_download() {
    NSURL *u = nil;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        u = [NSURL URLWithString:[NSString stringWithUTF8String:g_asset_url.c_str()]];
    }
    if (!u || ![u.scheme isEqualToString:@"https"]) {
        fail("no download address");
        return;
    }
    NSURLSessionDownloadTask *t =
        [[NSURLSession sharedSession] downloadTaskWithURL:u
                                        completionHandler:^(NSURL *loc, NSURLResponse *r, NSError *e) {
                                          downloaded(loc, r, e);
                                        }];
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_task = t;
        g_state = DOWNLOADING;
    }
    say("downloading %s", g_asset_name);
    [t resume];
}

void checked(NSData *data, NSURLResponse *response, NSError *error) {
    NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
    NSDictionary *json = nil;
    if (!error && data && [http isKindOfClass:[NSHTTPURLResponse class]] && http.statusCode == 200)
        json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![json isKindOfClass:[NSDictionary class]] || ![json[@"tag_name"] isKindOfClass:[NSString class]]) {
        fail("no answer from GitHub");
        return;
    }
    NSString *tag = json[@"tag_name"], *page = json[@"html_url"];
    std::string url, name, digest;
    long long size = 0;
    if ([json[@"assets"] isKindOfClass:[NSArray class]])
        for (NSDictionary *a in json[@"assets"]) {
            if (![a isKindOfClass:[NSDictionary class]] || ![a[@"name"] isKindOfClass:[NSString class]])
                continue;
            NSString *n = a[@"name"];
            if (![n hasPrefix:@"NFS-Carbon-Setup"] || ![n hasSuffix:@".dmg"] || [n containsString:@"/"])
                continue;
            name = n.UTF8String;
            if ([a[@"browser_download_url"] isKindOfClass:[NSString class]])
                url = [a[@"browser_download_url"] UTF8String];
            if ([a[@"digest"] isKindOfClass:[NSString class]] && [a[@"digest"] hasPrefix:@"sha256:"])
                digest = [[a[@"digest"] substringFromIndex:7] lowercaseString].UTF8String;
            if ([a[@"size"] isKindOfClass:[NSNumber class]])
                size = [a[@"size"] longLongValue];
        }
    std::lock_guard<std::mutex> lock(g_mu);
    g_latest = tag.UTF8String[0] == 'v' || tag.UTF8String[0] == 'V' ? tag.UTF8String + 1 : tag.UTF8String;
    g_page = [page isKindOfClass:[NSString class]] ? page.UTF8String : "";
    g_asset_url = url;
    g_asset_name = name;
    g_digest = digest.size() == 64 ? digest : "";
    g_asset_size = size;
    g_state = compare_versions(g_latest.c_str(), g_current.c_str()) > 0 ? NEWER : UP_TO_DATE;
    say("latest %s, this app %s", g_latest, g_current);
}

void open_page(const std::string &page) {
    NSURL *u = [NSURL URLWithString:[NSString stringWithUTF8String:page.c_str()]];
    if (u && [u.scheme isEqualToString:@"https"])
        dispatch_async(dispatch_get_main_queue(), ^{
          [[NSWorkspace sharedWorkspace] openURL:u];
        });
}

void launch_setup(NSString *setup) {
    NSString *game = @"";
    if (NSString *p = [[NSBundle mainBundle] pathForResource:@"game-folder" ofType:@"txt"])
        game = [[NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:nil]
                    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] ?: @"";
    NSString *dest = [[[NSBundle mainBundle] bundlePath] stringByDeletingLastPathComponent];
    NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.arguments = @[ @"--update", game, dest ];
    cfg.createsNewApplicationInstance = YES;
    cfg.activates = YES;
    say("starting Setup to rebuild from %s into %s", game.UTF8String, dest.UTF8String);
    dispatch_async(dispatch_get_main_queue(), ^{
      [[NSWorkspace sharedWorkspace]
          openApplicationAtURL:[NSURL fileURLWithPath:setup]
                 configuration:cfg
             completionHandler:^(NSRunningApplication *app, NSError *error) {
               if (!app) {
                   fail(std::string("Setup did not start: ") +
                        (error ? error.localizedDescription.UTF8String : "unknown"));
                   return;
               }
               // Setup rebuilds this app, so the game has to be closed: the same quit as Command-Q.
               SDL_Event e;
               SDL_zero(e);
               e.type = SDL_EVENT_QUIT;
               SDL_PushEvent(&e);
             }];
    });
}

} // namespace

extern "C" int host_update_available(void) {
    return info_string(@"RecompReleasesRepo").length > 0;
}

extern "C" void host_update_activate(void) {
    NSString *repo = info_string(@"RecompReleasesRepo");
    if (!repo.length)
        return;
    std::unique_lock<std::mutex> lock(g_mu);
    switch (g_state) {
    case CHECKING:
    case DOWNLOADING:
    case PREPARING:
        return;
    case NEWER:
        if (g_asset_url.empty() || g_digest.empty()) {
            const std::string page = g_page;
            lock.unlock();
            open_page(page); // no Setup disk image with a checksum: the release page instead
            return;
        }
        lock.unlock();
        start_download();
        return;
    case READY: {
        NSString *setup = g_setup_app;
        lock.unlock();
        launch_setup(setup);
        return;
    }
    default:
        break;
    }
    g_current = current_version();
    g_state = CHECKING;
    lock.unlock();
    NSURL *u = [NSURL URLWithString:[NSString stringWithFormat:@"https://api.github.com/repos/%@/releases/latest", repo]];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:u
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:15];
    [req setValue:@"application/vnd.github+json" forHTTPHeaderField:@"Accept"];
    [[[NSURLSession sharedSession] dataTaskWithRequest:req
                                     completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
                                       checked(d, r, e);
                                     }] resume];
}

extern "C" void host_update_status(char *text, size_t cap) {
    if (!text || !cap)
        return;
    std::lock_guard<std::mutex> lock(g_mu);
    switch (g_state) {
    case IDLE:
        snprintf(text, cap, "Check");
        break;
    case CHECKING:
        snprintf(text, cap, "Checking...");
        break;
    case UP_TO_DATE:
        snprintf(text, cap, "Up to date (%s)", g_current.c_str());
        break;
    case NEWER:
        if (g_asset_url.empty() || g_digest.empty())
            snprintf(text, cap, "%s is out: open its page", g_latest.c_str());
        else
            snprintf(text, cap, "%s is out: download (%lld MB)", g_latest.c_str(), (g_asset_size + 524288) >> 20);
        break;
    case DOWNLOADING: {
        const long long got = g_task ? g_task.countOfBytesReceived : 0;
        snprintf(text, cap, "Downloading %lld%%", g_asset_size > 0 ? got * 100 / g_asset_size : 0);
        break;
    }
    case PREPARING:
        snprintf(text, cap, "Checking the download...");
        break;
    case READY:
        snprintf(text, cap, "%s ready: quit and update", g_latest.c_str());
        break;
    case FAILED:
        snprintf(text, cap, "Failed: press to retry");
        break;
    }
}

// The failure (or the last step) in words, for the row's help line.
extern "C" void host_update_detail(char *text, size_t cap) {
    if (!text || !cap)
        return;
    std::lock_guard<std::mutex> lock(g_mu);
    switch (g_state) {
    case FAILED:
        snprintf(text, cap, "%s.", g_error.c_str());
        break;
    case READY:
        snprintf(text, cap, "Press to close the game and open Setup. It rebuilds the game with your game folder "
                            "and keeps your saves, settings, HD UI and button icons; then the game starts again.");
        break;
    default:
        snprintf(text, cap, "Asks GitHub for a newer version only when you press it. An update downloads the "
                            "new Setup, checks it, then rebuilds the game on this Mac (several minutes).");
        break;
    }
}

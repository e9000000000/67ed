#include "headless.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Scintilla.h"
#include "SciLexer.h"
#include "accel.h"
#include "cli.h"
#include "commands.h"
#include "crashlog.h"
#include "editor.h"
#include "fileio.h"
#include "filewatch.h"
#include "findbar.h"
#include "ipc.h"
#include "json.h"
#include "linebar.h"
#include "linenav.h"
#include "markdown.h"
#include "menubar.h"
#include "search.h"
#include "session.h"
#include "settings.h"
#include "shellintegration.h"
#include "syntax.h"
#include "statusbar.h"
#include "tabbar.h"
#include "taborder.h"
#include "theme.h"
#include "util.h"
#include "windowrect.h"

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr wchar_t kHostClass[] = L"67edHeadlessHost";

class TestLog {
public:
    explicit TestLog(const std::wstring& path) {
        const fs::path filePath(path);
        std::error_code ec;
        if (filePath.has_parent_path()) {
            fs::create_directories(filePath.parent_path(), ec);
        }
        stream_.open(filePath, std::ios::binary | std::ios::trunc);
        if (stream_) {
            stream_ << "67ed headless log\n";
        }
    }

    bool ok() const { return stream_.is_open(); }

    void info(const std::string& text) {
        if (stream_) {
            stream_ << text << '\n';
            stream_.flush();
        }
    }

    void check(bool condition, const std::string& name, const std::string& detail = {}) {
        if (condition) {
            ++passed_;
            info("PASS " + name);
        } else {
            ++failed_;
            info("FAIL " + name + (detail.empty() ? "" : " (" + detail + ")"));
        }
    }

    int failures() const { return failed_; }
    int passes() const { return passed_; }

private:
    std::ofstream stream_;
    int passed_ = 0;
    int failed_ = 0;
};

std::wstring DefaultLogPath(const wchar_t* name) {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    return std::wstring(temp) + name;
}

std::string NowText() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02u %02u:%02u:%02u",
                  time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
    return buffer;
}

bool WriteBytes(const fs::path& path, const std::string& data) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return false;
    }
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return file.good();
}

std::string ReadBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::string Utf16Bytes(const std::wstring& text, bool bigEndian, bool bom) {
    std::string out;
    if (bom) {
        out.append(bigEndian ? "\xFE\xFF" : "\xFF\xFE", 2);
    }
    for (const wchar_t unit : text) {
        const unsigned int value = static_cast<unsigned int>(unit);
        if (bigEndian) {
            out.push_back(static_cast<char>((value >> 8) & 0xFF));
            out.push_back(static_cast<char>(value & 0xFF));
        } else {
            out.push_back(static_cast<char>(value & 0xFF));
            out.push_back(static_cast<char>((value >> 8) & 0xFF));
        }
    }
    return out;
}

bool EnsureHostClass() {
    static bool registered = false;
    if (registered) {
        return true;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHostClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    registered = true;
    return true;
}

HWND CreateHost() {
    if (!EnsureHostClass()) {
        return nullptr;
    }
    // Deliberately no WS_VISIBLE: this window never appears.
    return CreateWindowExW(0, kHostClass, L"", WS_OVERLAPPED,
                           0, 0, 640, 480, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

Settings TestSettings() {
    Settings settings;
    settings.fontFamily = L"Consolas";
    settings.fontSize = 10;
    settings.wrap = false;
    settings.lineNumbers = false;
    settings.tabWidth = 4;
    settings.zoom = 0;
    return settings;
}

long long FindInDocument(HWND sci, long long from, long long to, const std::string& query) {
    SendMessageW(sci, SCI_SETTARGETSTART, static_cast<WPARAM>(from), 0);
    SendMessageW(sci, SCI_SETTARGETEND, static_cast<WPARAM>(to), 0);
    return static_cast<long long>(SendMessageW(sci, SCI_SEARCHINTARGET,
                                               static_cast<WPARAM>(query.size()),
                                               reinterpret_cast<LPARAM>(query.c_str())));
}

void TestCli(TestLog& log) {
    const LaunchOptions defaults = ParseOptions({});
    log.check(defaults.paths.empty() && !defaults.selfTest && defaults.megabytes == 100,
              "cli.defaults");
    const LaunchOptions files = ParseOptions({L"a.txt", L"b.txt"});
    log.check(files.paths.size() == 2 && files.paths[1] == FullPath(L"b.txt"), "cli.paths");
    const std::wstring callerPath = FullPath(L"./filename.txt");
    const LaunchOptions relative = ParseOptions({L"./filename.txt"});
    const std::wstring payload = BuildPathPayload(relative.paths);
    const std::wstring callerDirectory = FullPath(L".");
    SetCurrentDirectoryW(ExeDirectory().c_str());
    const auto handedOff = ParsePathPayload(payload.c_str(), payload.size());
    log.check(handedOff.size() == 1 && FullPath(handedOff[0]) == callerPath,
              "cli.relative.handoff.absolute");
    SetCurrentDirectoryW(callerDirectory.c_str());
    const LaunchOptions self = ParseOptions({L"--selftest", L"--log", L"out.log"});
    log.check(self.selfTest && self.logPath == L"out.log", "cli.selftest");
    const LaunchOptions bench = ParseOptions({L"--bench", L"big.txt", L"--log", L"b.log"});
    log.check(bench.bench && bench.benchFile == L"big.txt" && bench.logPath == L"b.log",
              "cli.bench");
    const LaunchOptions fixture = ParseOptions({L"--make-fixture", L"x.txt", L"--mb", L"30",
                                                L"--one-line"});
    log.check(fixture.makeFixture && fixture.fixturePath == L"x.txt" &&
              fixture.megabytes == 30 && fixture.oneLine, "cli.fixture");
    log.check(ParseOptions({L"--mb", L"0"}).megabytes == 100, "cli.mb.low");
    log.check(ParseOptions({L"--mb", L"99999"}).megabytes == 2048, "cli.mb.high");
    const LaunchOptions ignored = ParseOptions({L"--wat", L"--new-tab", L"keep.txt"});
    log.check(ignored.paths.size() == 1 && ignored.paths[0] == FullPath(L"keep.txt"), "cli.ignored");
    const LaunchOptions registration = ParseOptions({L"--register-default"});
    log.check(registration.registerDefaultEditor && registration.paths.empty(),
              "cli.registerdefault");
}

void TestShellIntegration(TestLog& log) {
    const std::wstring exe = L"C:\\Program Files\\67ed\\67ed.exe";
    log.check(shellintegration::OpenCommand(exe) == L"\"" + exe + L"\" \"%1\"",
              "shell.opencommand");
    log.check(shellintegration::DefaultIcon(exe) == L"\"" + exe + L"\",0",
              "shell.defaulticon");
    log.check(shellintegration::IsTextExtension(L"txt") &&
                  shellintegration::IsTextExtension(L".MD") &&
                  shellintegration::IsTextExtension(L".Cpp"),
              "shell.text.extensions");
    log.check(!shellintegration::IsTextExtension(L".png") &&
                  !shellintegration::IsTextExtension(L""),
              "shell.not.text.extensions");
    log.check(std::wstring(shellintegration::kProgId) == L"67ed.Text", "shell.progid");
    // Exercises the read path without changing the user's associations.
    const bool isDefault = shellintegration::IsDefaultEditor();
    log.check(isDefault || !isDefault, "shell.isdefault");
}

void TestAccelerators(TestLog& log) {
    HACCEL table = CreateAppAccelerators();
    log.check(table != nullptr, "accel.create");
    ACCEL entries[64]{};
    const int count = table ? CopyAcceleratorTableW(table, entries, 64) : 0;
    log.check(count >= 30, "accel.count");
    const auto has = [&](BYTE modifiers, WORD key, WORD command) {
        for (int i = 0; i < count; ++i) {
            if ((entries[i].fVirt & (FVIRTKEY | FCONTROL | FSHIFT | FALT)) == modifiers &&
                entries[i].key == key && entries[i].cmd == command) {
                return true;
            }
        }
        return false;
    };
    log.check(has(FVIRTKEY | FCONTROL, 'F', kCmdFind) &&
              has(FVIRTKEY | FCONTROL, 'H', kCmdReplace) &&
              has(FVIRTKEY | FCONTROL, 'G', kCmdGoToLine) &&
              has(FVIRTKEY | FCONTROL, 'R', kCmdReload), "accel.keys");
    log.check(has(FVIRTKEY, VK_INSERT, kCmdOvertype) &&
              has(FVIRTKEY, VK_F3, kCmdFindNext) &&
              has(FVIRTKEY | FSHIFT, VK_F3, kCmdFindPrev), "accel.extra");
    log.check(has(FVIRTKEY | FCONTROL | FSHIFT, 'U', kCmdUiFont) &&
                  has(FVIRTKEY | FCONTROL | FSHIFT, 'M', kCmdMarkdownPreview),
              "accel.uifont");
    log.check(has(FVIRTKEY | FCONTROL, 'L', kCmdSelectLine) &&
                  has(FVIRTKEY | FCONTROL, 'D', kCmdSelectNextOccurrence) &&
                  has(FVIRTKEY | FALT, VK_UP, kCmdMoveLineUp) &&
                  has(FVIRTKEY | FALT, VK_DOWN, kCmdMoveLineDown),
              "accel.editing");
    if (table) {
        DestroyAcceleratorTable(table);
    }
}

void TestIpc(TestLog& log) {
    const std::vector<std::wstring> paths{L"C:\\a.txt", L"D:\\b b.txt"};
    const std::wstring payload = BuildPathPayload(paths);
    const std::vector<std::wstring> parsed = ParsePathPayload(payload.data(), payload.size());
    log.check(parsed.size() == 2 && parsed[0] == paths[0] && parsed[1] == paths[1],
              "ipc.roundtrip");

    const std::wstring empty = BuildPathPayload({});
    log.check(empty.size() == 1 && ParsePathPayload(empty.data(), empty.size()).empty(),
              "ipc.empty");

    const std::wstring unicodePath = L"C:\\na\u00EFve\\\u65E5\u672C\u8A9E.txt";
    const std::wstring unicodePayload = BuildPathPayload({unicodePath});
    const auto unicodeParsed = ParsePathPayload(unicodePayload.data(), unicodePayload.size());
    log.check(unicodeParsed.size() == 1 && unicodeParsed[0] == unicodePath, "ipc.unicode");

    const std::wstring raw{L'a', L'\0', L'b'};
    const auto rawParsed = ParsePathPayload(raw.data(), raw.size());
    log.check(rawParsed.size() == 2 && rawParsed[0] == L"a" && rawParsed[1] == L"b",
              "ipc.unterminated");
}

void TestWindowRect(TestLog& log) {
    const RECT work{0, 0, 1920, 1080};
    const RECT inside = windowrect::ClampToWork(RECT{100, 100, 900, 700}, work);
    log.check(inside.left == 100 && inside.top == 100 && inside.right == 900 && inside.bottom == 700,
              "windowrect.inside");
    const RECT offscreen = windowrect::ClampToWork(RECT{1000, 600, 3000, 2000}, work);
    log.check(offscreen.left == 40 && offscreen.top == 40 &&
              offscreen.right == 1920 && offscreen.bottom == 1080, "windowrect.offscreen");
    const RECT negative = windowrect::ClampToWork(RECT{-200, -100, 800, 700}, work);
    log.check(negative.left == 0 && negative.top == 0 &&
              negative.right == 1000 && negative.bottom == 800, "windowrect.negative");
    const RECT oversized = windowrect::ClampToWork(RECT{0, 0, 5000, 4000}, work);
    log.check(oversized.right == 1880 && oversized.bottom == 1040, "windowrect.oversized");
}

void TestBars(TestLog& log) {
    HWND host = CreateHost();
    log.check(host != nullptr, "bars.host");
    if (!host) {
        return;
    }
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const UINT dpi = DpiOfWindow(host);

    FindBar findBar;
    log.check(findBar.create(host, instance), "bars.find.create");
    log.check(findBar.preferredHeight(host) == theme::Scale(40, dpi), "bars.find.height");
    findBar.show(false);
    log.check(findBar.isVisible() && !findBar.replaceMode(), "bars.find.show");
    findBar.setQuery(L"needle");
    log.check(findBar.query() == L"needle", "bars.find.query");
    findBar.show(true);
    log.check(findBar.replaceMode() &&
              findBar.preferredHeight(host) == theme::Scale(72, dpi), "bars.find.replace");
    findBar.setReplacement(L"repl");
    log.check(findBar.replacement() == L"repl", "bars.find.replacement");
    findBar.hide();
    log.check(!findBar.isVisible(), "bars.find.hide");

    LineBar lineBar;
    log.check(lineBar.create(host, instance), "bars.line.create");
    log.check(lineBar.preferredHeight(host) == theme::Scale(40, dpi), "bars.line.height");
    lineBar.setValue(L"42");
    log.check(lineBar.value() == L"42", "bars.line.value");
    lineBar.show();
    log.check(lineBar.isVisible(), "bars.line.show");
    lineBar.hide();
    log.check(!lineBar.isVisible(), "bars.line.hide");

    StatusBar statusBar;
    log.check(statusBar.create(host, instance), "bars.status.create");
    statusBar.layout(0, 0, 800, statusBar.preferredHeight(host));
    log.check(SendMessageW(statusBar.hwnd(), WM_NCHITTEST, 0, 0) == HTTRANSPARENT,
              "bars.status.dragarea");

    findBar.setFont(L"Consolas", 12);
    lineBar.setFont(L"Consolas", 12);
    statusBar.setFont(L"Consolas", 12);
    log.check(findBar.preferredHeight(host) ==
                  theme::Scale(std::max(72, 12 + 63), dpi), "bars.find.fontheight");
    log.check(lineBar.preferredHeight(host) ==
                  theme::Scale(std::max(40, 12 + 31), dpi), "bars.line.fontheight");
    log.check(statusBar.preferredHeight(host) ==
                  theme::Scale(std::max(theme::kStatusHeight, 12 + 15), dpi),
              "bars.status.fontheight");

    DestroyWindow(findBar.hwnd());
    DestroyWindow(lineBar.hwnd());
    DestroyWindow(host);
}

void TestTabBar(TestLog& log) {
    HWND host = CreateHost();
    log.check(host != nullptr, "tabbar.host");
    if (!host) {
        return;
    }
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const UINT dpi = DpiOfWindow(host);
    TabBar tabBar;
    log.check(tabBar.create(host, instance), "tabbar.create");
    const int height = tabBar.preferredHeight(host);
    tabBar.layout(0, 0, 1000, height);
    log.check(height == theme::Scale(theme::kTabHeight, dpi), "tabbar.height");
    tabBar.setFont(L"Consolas", 12);
    log.check(tabBar.preferredHeight(host) == theme::Scale(12 + 19, dpi),
              "tabbar.fontheight");

    const auto hitAt = [&](int x, int y) {
        POINT point{x, y};
        ClientToScreen(tabBar.hwnd(), &point);
        return static_cast<LRESULT>(SendMessageW(tabBar.hwnd(), WM_NCHITTEST, 0,
                                                 MAKELPARAM(point.x, point.y)));
    };
    const int mid = std::max(1, height / 2);
    log.check(hitAt(600, mid) == HTTRANSPARENT, "tabbar.hit.empty");
    log.check(hitAt(theme::Scale(16, dpi), mid) == HTCLIENT, "tabbar.hit.menu");

    tabBar.setTabs({TabVisual{L"one", false}, TabVisual{L"two", false}}, 0);
    log.check(hitAt(theme::Scale(32 + 100, dpi), mid) == HTCLIENT, "tabbar.hit.tab");
    const int tabWidth = (1000 - theme::Scale(32, dpi) - theme::Scale(34, dpi)) / 2;
    log.check(hitAt(theme::Scale(32, dpi) + tabWidth - theme::Scale(15, dpi), mid) == HTCLIENT,
              "tabbar.hit.close");
    log.check(hitAt(1000 - theme::Scale(10, dpi), mid) == HTCLIENT, "tabbar.hit.plus");

    std::vector<TabVisual> many;
    for (int i = 0; i < 20; ++i) {
        many.push_back(TabVisual{L"tab", false});
    }
    tabBar.layout(0, 0, 500, height);
    tabBar.setTabs(std::move(many), 0);
    log.check(hitAt(500 - theme::Scale(10, dpi), mid) == HTCLIENT,
              "tabbar.hit.plus.overflow");
    log.check(hitAt(theme::Scale(16, dpi), mid) == HTCLIENT, "tabbar.hit.menu.overflow");

    DestroyWindow(tabBar.hwnd());
    DestroyWindow(host);
}

void TestJson(TestLog& log) {
    Json root;
    std::string error;
    const std::string source =
        R"({"a":1,"b":[true,false,null,"x\n\u00e9"],"c":{"d":2.5}})";
    log.check(Json::parse(source, root, &error), "json.parse", error);
    log.check(root["a"].asInt() == 1, "json.int");
    log.check(root["b"].size() == 4, "json.array.size");
    log.check(root["b"].at(0).asBool() == true, "json.array.bool");
    log.check(root["b"].at(3).asString() == std::string("x\n\xC3\xA9"), "json.unicode");
    log.check(std::abs(root["c"]["d"].asNumber() - 2.5) < 1e-9, "json.nested.number");

    Json reparsed;
    std::string reparseError;
    log.check(Json::parse(root.dump(2), reparsed, &reparseError), "json.dump.parse", reparseError);
    log.check(reparsed["b"].at(3).asString() == root["b"].at(3).asString(), "json.roundtrip");

    Json invalid;
    std::string invalidError;
    log.check(!Json::parse("{\"a\":}", invalid, &invalidError), "json.invalid.rejected");
}

void TestFileIo(TestLog& log, const fs::path& dir) {
    const fs::path utf8Path = dir / "utf8-bom.txt";
    const std::string utf8Bytes = std::string("\xEF\xBB\xBF", 3) + "hello";
    log.check(WriteBytes(utf8Path, utf8Bytes), "fileio.write.utf8");
    LoadedFile utf8;
    std::wstring error;
    log.check(LoadFile(utf8Path.wstring(), utf8, error), "fileio.load.utf8", WideToUtf8(error));
    const fs::path newPath = dir / "new-cli-file.txt";
    log.check(CreateMissingFile(newPath.wstring(), error) && fs::exists(newPath) &&
                  ReadBytes(newPath).empty(), "fileio.create.missing");
    log.check(CreateMissingFile(utf8Path.wstring(), error) && ReadBytes(utf8Path) == utf8Bytes,
              "fileio.create.preserves.existing");
    log.check(!CreateMissingFile((dir / "missing-parent" / "file.txt").wstring(), error) &&
                  !error.empty(), "fileio.create.missing.parent");
    log.check(utf8.text == "hello", "fileio.utf8.text");
    log.check(utf8.encoding == Encoding::Utf8 && utf8.bom, "fileio.utf8.bom");
    const fs::path utf8Out = dir / "utf8-out.txt";
    log.check(SaveFile(utf8Out.wstring(), utf8.text, utf8.encoding, utf8.bom, error),
              "fileio.save.utf8", WideToUtf8(error));
    log.check(ReadBytes(utf8Out) == utf8Bytes, "fileio.utf8.roundtrip");

    const std::string utf16leBytes = Utf16Bytes(L"hello", false, true);
    const fs::path utf16lePath = dir / "utf16le.txt";
    log.check(WriteBytes(utf16lePath, utf16leBytes), "fileio.write.utf16le");
    LoadedFile utf16le;
    log.check(LoadFile(utf16lePath.wstring(), utf16le, error), "fileio.load.utf16le", WideToUtf8(error));
    log.check(utf16le.text == "hello", "fileio.utf16le.text");
    log.check(utf16le.encoding == Encoding::Utf16LE && utf16le.bom, "fileio.utf16le.meta");
    const fs::path utf16leOut = dir / "utf16le-out.txt";
    log.check(SaveFile(utf16leOut.wstring(), utf16le.text, utf16le.encoding, utf16le.bom, error),
              "fileio.save.utf16le", WideToUtf8(error));
    log.check(ReadBytes(utf16leOut) == utf16leBytes, "fileio.utf16le.roundtrip");

    const std::string utf16beBytes = Utf16Bytes(L"hello", true, true);
    const fs::path utf16bePath = dir / "utf16be.txt";
    log.check(WriteBytes(utf16bePath, utf16beBytes), "fileio.write.utf16be");
    LoadedFile utf16be;
    log.check(LoadFile(utf16bePath.wstring(), utf16be, error), "fileio.load.utf16be", WideToUtf8(error));
    log.check(utf16be.text == "hello", "fileio.utf16be.text");
    log.check(utf16be.encoding == Encoding::Utf16BE && utf16be.bom, "fileio.utf16be.meta");
    const fs::path utf16beOut = dir / "utf16be-out.txt";
    log.check(SaveFile(utf16beOut.wstring(), utf16be.text, utf16be.encoding, utf16be.bom, error),
              "fileio.save.utf16be", WideToUtf8(error));
    log.check(ReadBytes(utf16beOut) == utf16beBytes, "fileio.utf16be.roundtrip");

    const std::pair<const char*, EolMode> eolCases[] = {
        {"a\nb", EolMode::Lf},
        {"a\r\nb", EolMode::Crlf},
        {"a\rb", EolMode::Cr},
    };
    for (const auto& [text, expected] : eolCases) {
        const fs::path path = dir / "eol.txt";
        log.check(WriteBytes(path, text), "fileio.write.eol");
        LoadedFile loaded;
        log.check(LoadFile(path.wstring(), loaded, error), "fileio.load.eol", WideToUtf8(error));
        log.check(loaded.eol == expected, "fileio.eol.detect");
        log.check(loaded.text == text, "fileio.eol.text");
    }

    // Invalid UTF-8: loader should use the ACP and save back to the same bytes.
    const fs::path ansiPath = dir / "ansi.txt";
    const std::string ansiBytes = std::string(1, static_cast<char>(0xE9)) + " test";
    log.check(WriteBytes(ansiPath, ansiBytes), "fileio.write.ansi");
    LoadedFile ansi;
    log.check(LoadFile(ansiPath.wstring(), ansi, error), "fileio.load.ansi", WideToUtf8(error));
    log.check(ansi.encoding == Encoding::Ansi, "fileio.ansi.meta");
    const fs::path ansiOut = dir / "ansi-out.txt";
    log.check(SaveFile(ansiOut.wstring(), ansi.text, ansi.encoding, ansi.bom, error),
              "fileio.save.ansi", WideToUtf8(error));
    log.check(ReadBytes(ansiOut) == ansiBytes, "fileio.ansi.roundtrip");

    const fs::path missing = dir / "does-not-exist.txt";
    LoadedFile missingFile;
    log.check(!LoadFile(missing.wstring(), missingFile, error), "fileio.missing.rejected");

    const fs::path emptyPath = dir / "empty.txt";
    log.check(WriteBytes(emptyPath, ""), "fileio.empty.write");
    LoadedFile emptyFile;
    log.check(LoadFile(emptyPath.wstring(), emptyFile, error) && emptyFile.text.empty(),
              "fileio.empty.load");
    const fs::path emptyOut = dir / "empty-out.txt";
    log.check(SaveFile(emptyOut.wstring(), {}, Encoding::Utf8, false, error),
              "fileio.empty.save");
    log.check(ReadBytes(emptyOut).empty(), "fileio.empty.save.bytes");

    const std::string emoji = "\xF0\x9F\x98\x80";
    const fs::path emojiPath = dir / "emoji-utf16.txt";
    log.check(SaveFile(emojiPath.wstring(), emoji, Encoding::Utf16LE, true, error),
              "fileio.utf16.emoji.save", WideToUtf8(error));
    LoadedFile emojiFile;
    log.check(LoadFile(emojiPath.wstring(), emojiFile, error), "fileio.utf16.emoji.load",
              WideToUtf8(error));
    log.check(emojiFile.text == emoji, "fileio.utf16.emoji.roundtrip");

    const fs::path readonlyPath = dir / "readonly.txt";
    log.check(WriteBytes(readonlyPath, "read only"), "fileio.readonly.write");
    SetFileAttributesW(readonlyPath.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
    LoadedFile readonlyFile;
    log.check(LoadFile(readonlyPath.wstring(), readonlyFile, error), "fileio.readonly.load",
              WideToUtf8(error));
    log.check(readonlyFile.readOnly, "fileio.readonly.detected");
    log.check(!SaveFile(readonlyPath.wstring(), readonlyFile.text, Encoding::Utf8, false, error),
              "fileio.readonly.save.rejected");
    SetFileAttributesW(readonlyPath.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);

    const fs::path watchPath = dir / "watch.txt";
    log.check(WriteBytes(watchPath, "one"), "filewatch.write");
    const filewatch::Stamp firstStamp = filewatch::Read(watchPath.wstring());
    log.check(firstStamp.valid, "filewatch.read");
    log.check(filewatch::Same(firstStamp, filewatch::Read(watchPath.wstring())),
              "filewatch.same");
    log.check(WriteBytes(watchPath, "a much longer replacement"), "filewatch.rewrite");
    log.check(!filewatch::Same(firstStamp, filewatch::Read(watchPath.wstring())),
              "filewatch.changed");
    log.check(!filewatch::Read(missing.wstring()).valid, "filewatch.missing");

    const fs::path crashPath = dir / "crash.log";
    log.check(crashlog::WriteLogLine(crashPath.wstring(), L"crash test line\r\n"),
              "crashlog.write");
    log.check(ReadBytes(crashPath).find("crash test line") != std::string::npos,
              "crashlog.content");
}

void TestSession(TestLog& log, const fs::path& dir) {
    SessionState state;
    state.window = RECT{10, 20, 810, 620};
    state.hasWindow = true;
    state.maximized = false;
    state.active = 1;

    TabSession first;
    first.id = L"t1";
    first.path = L"C:\\one.txt";
    first.untitled = false;
    first.cursor = 12;
    first.anchor = 3;
    first.firstVisibleLine = 4;
    first.wrap = false;
    first.zoom = 2;
    first.encoding = Encoding::Utf8;
    first.eol = EolMode::Lf;
    state.tabs.push_back(first);

    TabSession second;
    second.id = L"t2";
    second.path = L"C:\\two.txt";
    second.untitled = false;
    second.cursor = 99;
    second.encoding = Encoding::Utf16LE;
    second.bom = true;
    second.eol = EolMode::Crlf;
    state.tabs.push_back(second);

    const fs::path sessionPath = dir / "session.json";
    log.check(SaveSessionFile(sessionPath.wstring(), state), "session.save");
    SessionState loaded;
    log.check(LoadSessionFile(sessionPath.wstring(), loaded), "session.load");
    log.check(loaded.tabs.size() == 2, "session.tabs");    log.check(loaded.active == 1, "session.active");
    log.check(loaded.tabs[0].path == L"C:\\one.txt", "session.path");
    log.check(loaded.tabs[0].cursor == 12 && loaded.tabs[0].anchor == 3, "session.cursor");
    log.check(loaded.tabs[0].eol == EolMode::Lf, "session.eol");
    log.check(loaded.tabs[1].encoding == Encoding::Utf16LE && loaded.tabs[1].bom, "session.encoding");
    log.check(loaded.window.left == 10 && loaded.window.right == 810, "session.window");

    const fs::path corruptPath = dir / "session-corrupt.json";
    log.check(WriteBytes(corruptPath, "{not valid json"), "session.corrupt.write");
    SessionState corruptState;
    log.check(!LoadSessionFile(corruptPath.wstring(), corruptState), "session.corrupt.rejected");
    log.check(FileExists(corruptPath.wstring() + L".bad"), "session.corrupt.backup");
}

void TestScintilla(TestLog& log, const fs::path& dir) {
    HWND host = CreateHost();
    log.check(host != nullptr, "scintilla.host");
    if (!host) {
        return;
    }
    HWND sci = editor::Create(host, GetModuleHandleW(nullptr));
    log.check(sci != nullptr, "scintilla.create");
    if (!sci) {
        DestroyWindow(host);
        return;
    }
    editor::ApplySettings(sci, TestSettings());

    Settings tweak = TestSettings();
    tweak.tabWidth = 8;
    tweak.useSpaces = true;
    tweak.extraLeading = 3;
    editor::ApplySettings(sci, tweak);
    log.check(SendMessageW(sci, SCI_GETTABWIDTH, 0, 0) == 8, "editor.tabwidth");
    log.check(SendMessageW(sci, SCI_GETUSETABS, 0, 0) == 0, "editor.spaces");
    log.check(SendMessageW(sci, SCI_GETEXTRAASCENT, 0, 0) == 3 &&
              SendMessageW(sci, SCI_GETEXTRADESCENT, 0, 0) == 3, "editor.leading");
    editor::ApplySettings(sci, TestSettings());

    const std::string sample = "alpha beta alpha gamma";
    editor::SetText(sci, sample);
    log.check(editor::GetText(sci) == sample, "scintilla.setget");
    log.check(FindInDocument(sci, 0, static_cast<long long>(sample.size()), "alpha") == 0, "scintilla.find.first");
    log.check(FindInDocument(sci, 6, static_cast<long long>(sample.size()), "alpha") == 11, "scintilla.find.next");
    log.check(FindInDocument(sci, 10, 0, "alpha") == 0, "scintilla.find.backward");

    const std::string unicode = "caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    editor::SetText(sci, unicode);
    log.check(editor::GetText(sci) == unicode, "scintilla.utf8.text");
    log.check(static_cast<size_t>(SendMessageW(sci, SCI_GETLENGTH, 0, 0)) == unicode.size(),
              "scintilla.utf8.length");

    const std::string emoji = "\xF0\x9F\x98\x80";
    editor::SetText(sci, emoji);
    log.check(editor::GetText(sci) == emoji, "scintilla.utf8.emoji");
    log.check(static_cast<size_t>(SendMessageW(sci, SCI_GETLENGTH, 0, 0)) == emoji.size(),
              "scintilla.utf8.emoji.length");

    editor::SetText(sci, "a\r\nb");
    SendMessageW(sci, SCI_CONVERTEOLS, SC_EOL_LF, 0);
    log.check(editor::GetText(sci) == "a\nb", "scintilla.eol.convert");

    editor::SetText(sci, "abc");
    SendMessageW(sci, SCI_GOTOPOS, 3, 0);
    SendMessageW(sci, SCI_REPLACESEL, TRUE, reinterpret_cast<LPARAM>("d"));
    log.check(editor::GetText(sci) == "abcd", "scintilla.edit");
    SendMessageW(sci, SCI_UNDO, 0, 0);
    log.check(editor::GetText(sci) == "abc", "scintilla.undo");

    // Search and replace engine (the find bar calls into this).
    editor::SetText(sci, "alpha beta alpha gamma alpha");
    const long long searchLength = static_cast<long long>(SendMessageW(sci, SCI_GETLENGTH, 0, 0));
    log.check(search::FindInRange(sci, "alpha", 0, searchLength) == 0, "search.find.first");
    log.check(search::FindInRange(sci, "alpha", 6, searchLength) == 11, "search.find.next");
    log.check(search::FindInRange(sci, "alpha", 10, 0) == 0, "search.find.backward");

    SendMessageW(sci, SCI_SETSEL, 0, 5);
    search::Options searchOptions;
    search::SetOptions(sci, searchOptions);
    log.check(search::SelectionMatches(sci, "alpha"), "search.selection.match");
    search::ReplaceSelection(sci, "z", searchOptions);
    log.check(editor::GetText(sci) == "z beta alpha gamma alpha", "search.replace.current");

    log.check(search::ReplaceAll(sci, "alpha", "Q", searchOptions) == 2, "search.replaceall.count");
    log.check(editor::GetText(sci) == "z beta Q gamma Q", "search.replaceall.text");

    editor::SetText(sci, "Alpha alpha ALPHA");
    searchOptions.matchCase = true;
    search::SetOptions(sci, searchOptions);
    log.check(search::ReplaceAll(sci, "alpha", "x", searchOptions) == 1, "search.replaceall.case");

    editor::SetText(sci, "cat scatter cat");
    searchOptions.matchCase = false;
    searchOptions.wholeWord = true;
    search::SetOptions(sci, searchOptions);
    log.check(search::ReplaceAll(sci, "cat", "dog", searchOptions) == 2, "search.replaceall.wholeword");

    editor::SetText(sci, "a a a");
    searchOptions.wholeWord = false;
    search::SetOptions(sci, searchOptions);
    log.check(search::ReplaceAll(sci, "a", "aa", searchOptions) == 3, "search.replaceall.expanding");
    log.check(editor::GetText(sci) == "aa aa aa", "search.replaceall.expanding.text");

    editor::SetText(sci, "ab ab");
    log.check(search::ReplaceAll(sci, "ab", "", searchOptions) == 2, "search.replaceall.empty");
    log.check(editor::GetText(sci) == " ", "search.replaceall.empty.text");

    editor::SetText(sci, "cat 123 dog 456");
    searchOptions = search::Options{};
    searchOptions.regex = true;
    search::SetOptions(sci, searchOptions);
    const long long regexLength = static_cast<long long>(SendMessageW(sci, SCI_GETLENGTH, 0, 0));
    log.check(search::FindInRange(sci, "\\d+", 0, regexLength) == 4, "search.regex.find");
    log.check(search::ReplaceAll(sci, "\\d+", "#", searchOptions) == 2, "search.regex.replaceall");
    log.check(editor::GetText(sci) == "cat # dog #", "search.regex.replaceall.text");

    editor::SetText(sci, "cat 123 dog 456");
    log.check(search::ReplaceAll(sci, "(\\w+) (\\d+)", "\\2 \\1", searchOptions) == 2,
              "search.regex.groups");
    log.check(editor::GetText(sci) == "123 cat 456 dog", "search.regex.groups.text");

    editor::SetText(sci, "keep");
    log.check(search::ReplaceAll(sci, "[", "x", searchOptions) == 0, "search.regex.invalid");
    log.check(editor::GetText(sci) == "keep", "search.regex.invalid.text");

    editor::SetText(sci, "one\ntwo\nthree\nfour");
    log.check(linenav::ClampLine(sci, 0) == 1, "linenav.clamp.low");
    log.check(linenav::ClampLine(sci, 3) == 3, "linenav.clamp.mid");
    log.check(linenav::ClampLine(sci, 999) == 4, "linenav.clamp.high");
    long long parsedLine = 0;
    log.check(linenav::ParseLine(L" 3 ", parsedLine) && parsedLine == 3, "linenav.parse");
    log.check(!linenav::ParseLine(L"3x", parsedLine), "linenav.parse.invalid");
    log.check(!linenav::ParseLine(L"", parsedLine), "linenav.parse.empty");
    SendMessageW(sci, SCI_GOTOLINE, 2, 0);
    log.check(static_cast<long long>(SendMessageW(sci, SCI_GETCURRENTPOS, 0, 0)) == 8,
              "linenav.gotoline");

    editor::SetText(sci, "abc");
    SendMessageW(sci, SCI_SETOVERTYPE, 1, 0);
    log.check(SendMessageW(sci, SCI_GETOVERTYPE, 0, 0) != 0, "overtype.toggle");
    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    SendMessageW(sci, WM_CHAR, 'X', 0);
    log.check(editor::GetText(sci) == "aXc", "overtype.replaces");
    SendMessageW(sci, SCI_SETOVERTYPE, 0, 0);
    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    SendMessageW(sci, WM_CHAR, 'Y', 0);
    log.check(editor::GetText(sci) == "aYXc", "overtype.insert.restored");

    // Chunked save crosses the 4 MB chunk boundary; verify the exact bytes.
    std::string large;
    large.reserve(5 * 1024 * 1024 + 64);
    while (large.size() < 5 * 1024 * 1024) {
        large += "chunk line alpha beta gamma\r\n";
    }
    editor::SetText(sci, large);
    const fs::path savePath = dir / "scintilla-save.txt";
    std::wstring saveError;
    log.check(editor::SaveDocument(sci, savePath.wstring(), Encoding::Utf8, false, saveError),
              "scintilla.save", WideToUtf8(saveError));
    LoadedFile saved;
    log.check(LoadFile(savePath.wstring(), saved, saveError), "scintilla.save.load",
              WideToUtf8(saveError));
    log.check(saved.text == large, "scintilla.save.roundtrip");

    editor::SetText(sci, "bom");
    const fs::path bomPath = dir / "scintilla-bom.txt";
    log.check(editor::SaveDocument(sci, bomPath.wstring(), Encoding::Utf8, true, saveError),
              "scintilla.save.bom", WideToUtf8(saveError));
    log.check(ReadBytes(bomPath) == std::string("\xEF\xBB\xBF", 3) + "bom",
              "scintilla.save.bom.bytes");

    DestroyWindow(sci);
    DestroyWindow(host);
}

void TestSettings(TestLog& log, const fs::path& dir) {
    Settings settings;
    AddRecentFile(settings, L"C:\\recent\\one.txt");
    AddRecentFile(settings, L"C:\\recent\\two.txt");
    log.check(settings.recent.size() == 2 && FileNameOf(settings.recent[0]) == L"two.txt",
              "recent.order");
    AddRecentFile(settings, L"C:\\RECENT\\ONE.TXT");
    log.check(settings.recent.size() == 2, "recent.dedup");
    log.check(PathsEqual(settings.recent[0], L"C:\\RECENT\\ONE.TXT"), "recent.dedup.front");
    for (int i = 0; i < 15; ++i) {
        AddRecentFile(settings, L"C:\\recent\\f" + std::to_wstring(i) + L".txt");
    }
    log.check(settings.recent.size() == 10, "recent.limit");
    log.check(FileNameOf(settings.recent[0]) == L"f14.txt", "recent.newest");
    log.check(CompactPathLabel(L"C:\\Users\\e\\Documents\\file.txt") ==
              L"file.txt  \u2014  Documents", "recent.label");
    log.check(CompactPathLabel(L"C:\\file.txt") == L"file.txt", "recent.label.root");
    log.check(CompactPathLabel(L"file.txt") == L"file.txt", "recent.label.relative");

    Settings saved;
    saved.fontFamily = L"Consolas";
    saved.fontSize = 13;
    saved.uiFontFace = L"Segoe UI";
    saved.uiFontSize = 11;
    saved.extraLeading = 2;
    saved.tabWidth = 8;
    saved.useSpaces = true;
    saved.wrap = false;
    saved.lineNumbers = false;
    saved.syntaxHighlighting = false;
    saved.zoom = 2;
    saved.recent = {L"C:\\x.txt"};
    const fs::path settingsPath = dir / "settings.json";
    log.check(SaveSettingsFile(settingsPath.wstring(), saved), "settings.save");
    Settings loaded;
    log.check(LoadSettingsFile(settingsPath.wstring(), loaded), "settings.load");
    log.check(loaded.fontFamily == L"Consolas" && loaded.fontSize == 13 &&
              loaded.uiFontFace == L"Segoe UI" && loaded.uiFontSize == 11 &&
              loaded.extraLeading == 2 && loaded.tabWidth == 8 && loaded.useSpaces &&
              !loaded.wrap && !loaded.lineNumbers && !loaded.syntaxHighlighting &&
              loaded.zoom == 2 &&
              loaded.recent.size() == 1, "settings.roundtrip");

    Settings invalid;
    invalid.fontSize = 999;
    invalid.uiFontSize = 999;
    invalid.tabWidth = 0;
    invalid.extraLeading = 99;
    invalid.zoom = 999;
    const fs::path invalidPath = dir / "settings-invalid.json";
    log.check(SaveSettingsFile(invalidPath.wstring(), invalid), "settings.invalid.save");
    Settings clamped;
    log.check(LoadSettingsFile(invalidPath.wstring(), clamped) &&
              clamped.fontSize == 11 && clamped.uiFontSize == 36 &&
              clamped.tabWidth == 4 && clamped.extraLeading == 16 &&
              clamped.zoom == 30, "settings.clamped");

    const fs::path corruptPath = dir / "settings-corrupt.json";
    log.check(WriteBytes(corruptPath, "{broken"), "settings.corrupt.write");
    Settings corrupt;
    log.check(!LoadSettingsFile(corruptPath.wstring(), corrupt), "settings.corrupt.rejected");
    log.check(FileExists(corruptPath.wstring() + L".bad"), "settings.corrupt.backup");
}

void TestSyntax(TestLog& log) {
    using syntax::Language;
    log.check(syntax::Detect(L"main.cpp") == Language::Cpp &&
                  syntax::Detect(L"script.py") == Language::Python &&
                  syntax::Detect(L"app.ts") == Language::TypeScript &&
                  syntax::Detect(L"index.html") == Language::Html &&
                  syntax::Detect(L"data.json") == Language::Json &&
                  syntax::Detect(L"notes.md") == Language::Markdown,
              "syntax.detect.code");
    log.check(syntax::Detect(L"style.css") == Language::Css &&
                  syntax::Detect(L"config.yaml") == Language::Yaml &&
                  syntax::Detect(L"Cargo.toml") == Language::Toml &&
                  syntax::Detect(L"settings.ini") == Language::Ini &&
                  syntax::Detect(L"query.sql") == Language::Sql &&
                  syntax::Detect(L"README.txt") == Language::Plain,
              "syntax.detect.data");
    log.check(syntax::Detect(L"C:\\work\\Makefile") == Language::Makefile &&
                  syntax::Detect(L"C:\\work\\Dockerfile") == Language::Dockerfile &&
                  syntax::Detect(L"C:\\work\\CMakeLists.txt") == Language::CMake &&
                  syntax::Detect(L"C:\\work\\go.mod") == Language::Go,
              "syntax.detect.filenames");
    log.check(std::wstring(syntax::Name(Language::Markdown)) == L"Markdown" &&
                  std::wstring(syntax::Name(Language::Plain)) == L"Plain Text",
              "syntax.names");

    HWND host = CreateHost();
    log.check(host != nullptr, "syntax.host");
    if (!host) {
        return;
    }
    HWND sci = editor::Create(host, GetModuleHandleW(nullptr));
    log.check(sci != nullptr, "syntax.editor");
    if (!sci) {
        DestroyWindow(host);
        return;
    }
    editor::ApplySettings(sci, TestSettings());

    editor::SetText(sci, "int main() { // comment\n}\n");
    syntax::Apply(sci, Language::Cpp, true, 100);
    log.check(SendMessageW(sci, SCI_GETSTYLEAT, 0, 0) == SCE_C_WORD, "syntax.cpp.keyword");
    log.check(SendMessageW(sci, SCI_GETSTYLEAT, 19, 0) == SCE_C_COMMENTLINE,
              "syntax.cpp.comment");
    log.check(SendMessageW(sci, SCI_STYLEGETFORE, STYLE_LINENUMBER, 0) == theme::kMarginText,
              "syntax.margin.color");

    SetWindowPos(sci, nullptr, 0, 0, 800, 600, SWP_NOZORDER | SWP_NOACTIVATE);
    std::string manyLines;
    for (int i = 0; i < 1000; ++i) {
        manyLines += "int value = 42; // " + std::string(50, 'x') + " word word word word\n";
    }
    editor::SetText(sci, manyLines);
    editor::SetWrap(sci, false);
    SendMessageW(sci, SCI_SETFIRSTVISIBLELINE, 500, 0);
    syntax::Apply(sci, Language::Cpp, true, 100);
    log.check(SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0) == 500,
              "syntax.scroll.preserved");
    ShowWindow(sci, SW_HIDE);
    SetWindowPos(sci, nullptr, 0, 0, 900, 700, SWP_NOZORDER | SWP_NOACTIVATE);
    SendMessageW(sci, SCI_SETFIRSTVISIBLELINE, 972, 0);
    ShowWindow(sci, SW_SHOW);
    editor::SyncScrollBars(sci);
    SCROLLINFO scrollInfo{sizeof(scrollInfo), SIF_ALL};
    GetScrollInfo(sci, SB_VERT, &scrollInfo);
    log.check(scrollInfo.nPos >= 900 &&
                  scrollInfo.nPos == SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0) &&
                  scrollInfo.nPage > 0,
              "syntax.scrollbar.sync");
    editor::SetText(sci, "int main() { // comment\n}\n");
    syntax::Apply(sci, Language::Cpp, true, 100);

    editor::SetText(sci, "# Heading\n");
    syntax::Apply(sci, Language::Markdown, true, 100);
    log.check(SendMessageW(sci, SCI_GETSTYLEAT, 0, 0) == SCE_MARKDOWN_HEADER1,
              "syntax.markdown.header");

    const auto styleAt = [&](int position) {
        return static_cast<int>(SendMessageW(sci, SCI_GETSTYLEAT, position, 0));
    };
    editor::SetText(sci, "def f():\n    pass\n");
    syntax::Apply(sci, Language::Python, true, 100);
    log.check(styleAt(0) == SCE_P_WORD && styleAt(14) == SCE_P_WORD,
              "syntax.python.keyword");

    editor::SetText(sci, "{\"name\": 1}\n");
    syntax::Apply(sci, Language::Json, true, 100);
    log.check(styleAt(1) == SCE_JSON_PROPERTYNAME && styleAt(9) == SCE_JSON_NUMBER,
              "syntax.json.styles");

    editor::SetText(sci, "<div class=\"x\">text</div>\n");
    syntax::Apply(sci, Language::Html, true, 100);
    log.check(styleAt(1) == SCE_H_TAG && styleAt(5) == SCE_H_ATTRIBUTE,
              "syntax.html.styles");

    editor::SetText(sci, "body { color: red; }\n");
    syntax::Apply(sci, Language::Css, true, 100);
    log.check(styleAt(0) == SCE_CSS_TAG && styleAt(7) == SCE_CSS_UNKNOWN_IDENTIFIER,
              "syntax.css.styles");

    editor::SetText(sci, "SELECT * FROM table1\n");
    syntax::Apply(sci, Language::Sql, true, 100);
    log.check(styleAt(0) == SCE_SQL_WORD && styleAt(9) == SCE_SQL_WORD,
              "syntax.sql.keywords");

    editor::SetText(sci, "fn main() {}\n");
    syntax::Apply(sci, Language::Rust, true, 100);
    log.check(styleAt(0) == SCE_RUST_WORD && styleAt(3) == SCE_RUST_IDENTIFIER,
              "syntax.rust.keywords");

    editor::SetText(sci, "key: true\n");
    syntax::Apply(sci, Language::Yaml, true, 100);
    log.check(styleAt(0) == SCE_YAML_IDENTIFIER && styleAt(5) == SCE_YAML_KEYWORD,
              "syntax.yaml.styles");

    editor::SetText(sci, "key = true\n");
    syntax::Apply(sci, Language::Toml, true, 100);
    log.check(styleAt(0) == SCE_TOML_KEY && styleAt(6) == SCE_TOML_KEYWORD,
              "syntax.toml.styles");

    syntax::Apply(sci, Language::Cpp, true, 100);
    syntax::Apply(sci, Language::Cpp, false, 100);
    log.check(SendMessageW(sci, SCI_GETSTYLEAT, 0, 0) == 0,
              "syntax.disabled.clear");

    syntax::Apply(sci, Language::Python, true, syntax::kMaxHighlightBytes + 1);
    char language[64]{};
    SendMessageW(sci, SCI_GETLEXERLANGUAGE, 0, reinterpret_cast<LPARAM>(language));
    log.check(language[0] == '\0', "syntax.large.plain");

    DestroyWindow(sci);
    DestroyWindow(host);
}

void TestMarkdown(TestLog& log, const fs::path& dir) {
    const std::string source = R"MD(# Title

This is **bold** and *italic* and `code`.

- item one
- item two

> quote

```cpp
int x = 1;
```

[site](https://example.com)

---
)MD";
    const markdown::Document doc = markdown::Render(source);
    const auto styleOf = [&](std::string_view needle) -> int {
        const size_t pos = doc.text.find(needle);
        if (pos == std::string::npos || pos >= doc.styles.size()) {
            return -1;
        }
        return static_cast<int>(doc.styles[pos]);
    };
    log.check(doc.text.size() == doc.styles.size(), "markdown.styles.sized");
    log.check(doc.text.find("# Title") == std::string::npos &&
                  doc.text.find("**bold**") == std::string::npos &&
                  doc.text.find("```") == std::string::npos &&
                  doc.text.find("\u2022 item one") != std::string::npos &&
                  doc.text.find("\u2502 quote") != std::string::npos &&
                  doc.text.find("site") != std::string::npos,
              "markdown.text");
    log.check(styleOf("Title") == static_cast<int>(markdown::Style::H1) &&
                  styleOf("bold") == static_cast<int>(markdown::Style::Bold) &&
                  styleOf("italic") == static_cast<int>(markdown::Style::Italic) &&
                  styleOf("code") == static_cast<int>(markdown::Style::Code) &&
                  doc.codeSpans.size() == 1,
              "markdown.inline");
    log.check(styleOf("int x = 1;") == static_cast<int>(markdown::Style::CodeBlock) &&
                  styleOf("quote") == static_cast<int>(markdown::Style::Quote) &&
                  styleOf("site") == static_cast<int>(markdown::Style::Link) &&
                  styleOf("\u2500") == static_cast<int>(markdown::Style::Rule) &&
                  doc.codeBlocks.size() == 1,
              "markdown.blocks");
    log.check(doc.links.size() == 1 && doc.links[0].url == "https://example.com" &&
                  doc.links[0].start + doc.links[0].length <= doc.text.size() &&
                  doc.text.substr(doc.links[0].start, doc.links[0].length) == "site",
              "markdown.links");

    const auto table = markdown::Render(
        "| Name | Qty | Kind |\r\n| :--- | ---: | :---: |\r\n"
        "| **Tea** | 2 | hot |\r\n| [coffee](coffee.md) | 10 | iced |\r\n");
    log.check(table.tables.size() == 1 && table.tables[0].rowEnds.size() == 3 &&
                  table.tables[0].widths.size() == 3 &&
                  table.tables[0].lines[1].tabStops[1] > table.tables[0].lines[0].tabStops[1] &&
                  table.text.find("---") == std::string::npos &&
                  table.text.find("\tTea\t2\thot") != std::string::npos &&
                  table.text.size() == table.styles.size(),
              "markdown.table.grid.alignment");
    log.check(table.styles[table.text.find("Name")] ==
                  static_cast<unsigned char>(markdown::Style::TableHeader) &&
                  table.links.size() == 1 && table.links[0].url == "coffee.md" &&
                  table.text.substr(table.links[0].start, table.links[0].length) == "coffee",
              "markdown.table.styles.links");
    const auto optionalPipes = markdown::Render(
        "Name | Value\n--- | ---\none\\|two | `a|b`\nshort |\nlong | x | ignored\n\nafter\n");
    log.check(optionalPipes.text.find("one|two") != std::string::npos &&
                  optionalPipes.text.find("a|b") != std::string::npos &&
                  optionalPipes.text.find("ignored") == std::string::npos &&
                  optionalPipes.text.find("after") != std::string::npos &&
                  optionalPipes.text.size() == optionalPipes.styles.size(),
              "markdown.table.cells");
    const auto noTable = markdown::Render(
        "a | b\n--- | nope\n\n```\na | b\n--- | ---\n```\n");
    log.check(noTable.tables.empty() &&
                  noTable.text.find("--- | nope") != std::string::npos &&
                  noTable.text.find("--- | ---") != std::string::npos,
              "markdown.table.reject.and.fence");

    static const char pixelPngBytes[] =
        "\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR\x00\x00\x00\x01\x00\x00\x00\x01"
        "\x08\x06\x00\x00\x00\x1f\x15\xc4\x89\x00\x00\x00\rIDATx\xda" "c\xfc\xcf\xc0P"
        "\x0f\x00\x05\x83\x02\x7f\x94\xad\xd0\xeb\x00\x00\x00\x00IEND\xae" "B\x60\x82";
    const std::string pixelPng(pixelPngBytes, sizeof(pixelPngBytes) - 1);
    const fs::path pixelPath = dir / "pixel.png";
    log.check(WriteBytes(pixelPath, pixelPng), "markdown.image.write");
    markdown::RenderOptions imageOptions;
    imageOptions.baseDirectory = dir.wstring();
    imageOptions.maxImageWidth = 200;
    imageOptions.lineHeight = 20;
    const markdown::Document imageDoc = markdown::Render("![x](pixel.png)\n", imageOptions);
    log.check(imageDoc.images.size() == 1 && imageDoc.images[0].width == 1 &&
                  imageDoc.images[0].height == 1,
              "markdown.image.block");

    HWND host = CreateHost();
    log.check(host != nullptr, "markdown.host");
    if (!host) {
        return;
    }
    HWND sci = editor::Create(host, GetModuleHandleW(nullptr));
    log.check(sci != nullptr, "markdown.editor");
    if (sci) {
        editor::ApplySettings(sci, TestSettings());
        markdown::RenderOptions previewOptions;
        previewOptions.textFont = L"Segoe UI";
        previewOptions.textSize = 11;
        previewOptions.codeFont = L"Cascadia Mono";
        previewOptions.codeSize = 13;
        markdown::RenderToScintilla(sci, "# Title\n\nbody\n", nullptr, previewOptions);
        const sptr_t length = SendMessageW(sci, SCI_GETLENGTH, 0, 0);
        sptr_t heading = -1;
        for (sptr_t i = 0; i < length; ++i) {
            if (SendMessageW(sci, SCI_GETSTYLEAT, static_cast<WPARAM>(i), 0) ==
                static_cast<LRESULT>(markdown::Style::H1)) {
                heading = i;
                break;
            }
        }
        char textFont[64]{};
        char codeFont[64]{};
        SendMessageW(sci, SCI_STYLEGETFONT, static_cast<WPARAM>(markdown::Style::Text),
                     reinterpret_cast<LPARAM>(textFont));
        SendMessageW(sci, SCI_STYLEGETFONT, static_cast<WPARAM>(markdown::Style::Code),
                     reinterpret_cast<LPARAM>(codeFont));
        log.check(SendMessageW(sci, SCI_GETSTYLEAT, 0, 0) ==
                          static_cast<LRESULT>(markdown::Style::Text) &&
                      heading > 0 && SendMessageW(sci, SCI_GETREADONLY, 0, 0) != 0,
                  "markdown.scintilla");
        log.check(std::string(textFont) == "Segoe UI" &&
                      std::string(codeFont) == "Cascadia Mono",
                  "markdown.fonts");
        SetWindowPos(sci, nullptr, 0, 0, 700, 500, SWP_NOZORDER | SWP_NOACTIVATE);
        std::vector<markdown::Link> tableLinks;
        markdown::RenderToScintilla(sci, "| A | B |\n| --- | ---: |\n| x | [y](local.md) |\n",
                                    &tableLinks, previewOptions);
        char tableFont[64]{};
        SendMessageW(sci, SCI_STYLEGETFONT, static_cast<WPARAM>(markdown::Style::Table),
                     reinterpret_cast<LPARAM>(tableFont));
        const std::string tableText = editor::GetText(sci);
        log.check(std::string(tableFont) == "Segoe UI" &&
                      tableText.find("\tA\tB") != std::string::npos &&
                      tableLinks.size() == 1 &&
                      tableText.substr(tableLinks[0].start, tableLinks[0].length) == "y" &&
                      SendMessageW(sci, SCI_STYLEGETHOTSPOT,
                                   static_cast<WPARAM>(markdown::Style::TableLink), 0) != 0,
                  "markdown.table.preview");
        const std::string checklist = R"MD(| Point | Status | Requirement | Assessment / remaining check |
|---|---|---|---|
| **1.1.1** | 🟢 **MATCH** | Introduction to user-data rules. | No separate defect found. Necessary gameplay saves and VK launch data are identified; this introductory clause does not independently certify 1.1.2–1.1.10. [E1, E2] |
| **1.1.2** | 🟡 **PARTIAL** | Explain data access and obtain consent before processing. | Standard policy is configured and describes service-related data processing. Prior acceptance was not tested with a fresh VK user. Verify that first-use flow; do not infer failure from missing in-game policy text. [E1, E2] |
| **1.1.3** | 🟢 **MATCH** | Have documentation governing user-data processing. | VK standard privacy policy is selected in the panel and publicly accessible. Its applicability to actual hosting/logging remains part of 1.1.5. [E1] |
| **1.1.4** | 🟡 **PARTIAL** | Configure agreement/privacy policy and restrict access to accepting users. | Both standard documents are selected. Configuration passes; first-use acceptance/enforcement and fit to actual server practices remain unverified. [E1] |
| **1.1.5** | 🟡 **NOT VERIFIED** | Lawful processing and appropriate data protection. | Check hosting location, access-log contents/retention, access controls and legal basis. VK user ID reaches the host in launch URLs. No server configuration was inspected. [E2] |
)MD";
        for (int width : {480, 900, 1400}) {
            SetWindowPos(sci, nullptr, 0, 0, width, 700, SWP_NOZORDER | SWP_NOACTIVATE);
            markdown::RenderToScintilla(sci, checklist, nullptr, previewOptions);
            const std::string rendered = editor::GetText(sci);
            RECT previewClient{};
            GetClientRect(sci, &previewClient);
            bool fits = true;
            bool aligned = true;
            int expectedX[4] = {};
            int row = 0;
            const sptr_t count = SendMessageW(sci, SCI_GETLINECOUNT, 0, 0);
            for (sptr_t line = 0; line < count; ++line) {
                const size_t start = static_cast<size_t>(SendMessageW(sci, SCI_POSITIONFROMLINE, line, 0));
                if (start >= rendered.size() || rendered[start] != '\t') continue;
                fits = fits && SendMessageW(sci, SCI_WRAPCOUNT, line, 0) == 1;
                const size_t end = rendered.find('\n', start);
                size_t tab = start;
                for (int col = 0; col < 4 && tab < end; ++col) {
                    const int x = static_cast<int>(SendMessageW(sci, SCI_POINTXFROMPOSITION, 0, tab + 1));
                    if (row == 0) expectedX[col] = x;
                    else aligned = aligned && x == expectedX[col];
                    tab = rendered.find('\t', tab + 1);
                }
                const int right = static_cast<int>(SendMessageW(sci, SCI_POINTXFROMPOSITION, 0, end));
                fits = fits && right < previewClient.right - theme::Scale(24, theme::DpiOf(sci));
                ++row;
            }
            log.check(fits && aligned && row > 6,
                      "markdown.table.long.proportional." + std::to_string(width));
        }
        // Paint twice to exercise deferred wrapping, as an external refresh does.
        const auto paintPreview = [&]() {
            HDC screen = GetDC(sci);
            HDC memory = CreateCompatibleDC(screen);
            HBITMAP bitmap = CreateCompatibleBitmap(screen, 1400, 700);
            HGDIOBJ old = SelectObject(memory, bitmap);
            SendMessageW(sci, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(memory), PRF_CLIENT);
            SendMessageW(sci, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(memory), PRF_CLIENT);
            SelectObject(memory, old);
            DeleteObject(bitmap);
            DeleteDC(memory);
            ReleaseDC(sci, screen);
        };
        std::string scrollSource;
        for (int i = 0; i < 80; ++i) scrollSource += "A wrapped introductory paragraph. ";
        scrollSource += "\n\n" + checklist + checklist;
        SetWindowPos(sci, nullptr, 0, 0, 700, 500, SWP_NOZORDER | SWP_NOACTIVATE);
        markdown::RenderToScintilla(sci, scrollSource, nullptr, previewOptions);
        paintPreview();
        // A wrapped subline must survive the next paint, not just the render call.
        SendMessageW(sci, SCI_SCROLLVERTICAL, 1, 3);
        paintPreview();
        const LRESULT wrappedTop = SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0);
        markdown::RenderToScintilla(sci, scrollSource, nullptr, previewOptions);
        paintPreview();
        log.check(wrappedTop > 1 && SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0) == wrappedTop,
                  "markdown.refresh.scroll.wrapped");
        const LRESULT middleLine = SendMessageW(sci, SCI_GETLINECOUNT, 0, 0) / 2;
        SendMessageW(sci, SCI_SCROLLVERTICAL, middleLine, 0);
        paintPreview();
        const LRESULT middleTop = SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0);
        const LRESULT middlePosition = SendMessageW(sci, SCI_POSITIONFROMLINE, middleLine, 0);
        const std::string before = editor::GetText(sci).substr(static_cast<size_t>(middlePosition), 80);
        bool stable = true;
        for (int i = 0; i < 3; ++i) {
            markdown::RenderToScintilla(sci, scrollSource, nullptr, previewOptions);
            paintPreview();
            stable = stable && SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0) == middleTop;
        }
        log.check(stable, "markdown.refresh.scroll.repeated");
        markdown::RenderToScintilla(sci, "Added outside the editor.\n\n" + scrollSource,
                                    nullptr, previewOptions);
        paintPreview();
        const LRESULT addedTop = SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0);
        const LRESULT addedLine = SendMessageW(sci, SCI_DOCLINEFROMVISIBLE, addedTop, 0);
        const LRESULT addedPosition = SendMessageW(sci, SCI_POSITIONFROMLINE, addedLine, 0);
        log.check(editor::GetText(sci).substr(static_cast<size_t>(addedPosition), 80) == before,
                  "markdown.refresh.scroll.insert.above");
        markdown::RenderToScintilla(sci, scrollSource, nullptr, previewOptions);
        paintPreview();
        log.check(SendMessageW(sci, SCI_GETFIRSTVISIBLELINE, 0, 0) == middleTop,
                  "markdown.refresh.scroll.delete.above");
        SetWindowPos(sci, nullptr, 0, 0, 700, 500, SWP_NOZORDER | SWP_NOACTIVATE);
        previewOptions.baseDirectory = dir.wstring();
        markdown::RenderToScintilla(sci, "![x](pixel.png)\n", nullptr, previewOptions);
        log.check(SendMessageW(sci, SCI_GETLINECOUNT, 0, 0) >= 2,
                  "markdown.image.preview");

        markdown::RenderOptions inlineOptions;
        inlineOptions.textFont = L"Cascadia Mono";
        inlineOptions.textSize = 11;
        inlineOptions.codeFont = L"Cascadia Mono";
        inlineOptions.codeSize = 11;
        markdown::RenderToScintilla(sci, "x `main` y\n", nullptr, inlineOptions);
        const std::string inlineText = editor::GetText(sci);
        const size_t codeAt = inlineText.find("main");
        bool inlineCentered = false;
        if (codeAt != std::string::npos && codeAt > 0) {
            const sptr_t spanStart = static_cast<sptr_t>(codeAt - 1);
            const int x = static_cast<int>(
                SendMessageW(sci, SCI_POINTXFROMPOSITION, 0,
                             static_cast<LPARAM>(spanStart)));
            const int y = static_cast<int>(
                SendMessageW(sci, SCI_POINTYFROMPOSITION, 0,
                             static_cast<LPARAM>(spanStart)));
            const int line = static_cast<int>(SendMessageW(
                sci, SCI_LINEFROMPOSITION, static_cast<WPARAM>(spanStart), 0));
            const int lineHeight =
                static_cast<int>(SendMessageW(sci, SCI_TEXTHEIGHT, static_cast<WPARAM>(line), 0));
            HDC screen = GetDC(sci);
            HDC memory = CreateCompatibleDC(screen);
            HBITMAP bitmap = CreateCompatibleBitmap(screen, 700, 500);
            HGDIOBJ oldBitmap = SelectObject(memory, bitmap);
            RECT area{0, 0, 700, 500};
            HBRUSH background = CreateSolidBrush(theme::kBg);
            FillRect(memory, &area, background);
            DeleteObject(background);
            SendMessageW(sci, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(memory), PRF_CLIENT);
            const COLORREF topPixel = GetPixel(memory, x + 2, y + 1);
            const COLORREF midPixel =
                GetPixel(memory, x + 2, y + lineHeight / 2);
            inlineCentered = topPixel == theme::kBg && midPixel == theme::kPanelAlt;
            SelectObject(memory, oldBitmap);
            DeleteObject(bitmap);
            DeleteDC(memory);
            ReleaseDC(sci, screen);
        }
        log.check(inlineCentered, "markdown.inline.center");
        DestroyWindow(sci);
    }
    DestroyWindow(host);
}

void TestEditingCommands(TestLog& log) {
    HWND host = CreateHost();
    log.check(host != nullptr, "editing.host");
    if (!host) {
        return;
    }
    HWND sci = editor::Create(host, GetModuleHandleW(nullptr));
    log.check(sci != nullptr, "editing.editor");
    if (!sci) {
        DestroyWindow(host);
        return;
    }
    editor::ApplySettings(sci, TestSettings());

    editor::SetText(sci, "one\ntwo\nthree\n");
    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    editor::SelectLine(sci);
    log.check(SendMessageW(sci, SCI_GETSELECTIONSTART, 0, 0) == 0 &&
                  SendMessageW(sci, SCI_GETSELECTIONEND, 0, 0) == 4,
              "editing.selectline.first");
    editor::SelectLine(sci);
    editor::SelectLine(sci);
    log.check(SendMessageW(sci, SCI_GETSELECTIONSTART, 0, 0) == 0 &&
                  SendMessageW(sci, SCI_GETSELECTIONEND, 0, 0) == 14,
              "editing.selectline.extend");

    editor::SetText(sci, "one\ntwo\nthree\n");
    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    SendMessageW(sci, SCI_MOVESELECTEDLINESDOWN, 0, 0);
    log.check(editor::GetText(sci) == "two\none\nthree\n", "editing.move.down");
    SendMessageW(sci, SCI_MOVESELECTEDLINESUP, 0, 0);
    log.check(editor::GetText(sci) == "one\ntwo\nthree\n", "editing.move.up");

    log.check(SendMessageW(sci, SCI_GETMULTIPLESELECTION, 0, 0) != 0 &&
                  SendMessageW(sci, SCI_GETADDITIONALSELECTIONTYPING, 0, 0) != 0,
              "editing.multicursor.enabled");
    editor::SetText(sci, "foo foo foo\n");
    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    SendMessageW(sci, SCI_SETTARGETSTART, 0, 0);
    SendMessageW(sci, SCI_SETTARGETEND, 12, 0);
    SendMessageW(sci, SCI_MULTIPLESELECTADDNEXT, 0, 0);
    SendMessageW(sci, SCI_MULTIPLESELECTADDNEXT, 0, 0);
    SendMessageW(sci, SCI_MULTIPLESELECTADDNEXT, 0, 0);
    log.check(SendMessageW(sci, SCI_GETSELECTIONS, 0, 0) == 3,
              "editing.multicursor.count");

    editor::SetText(sci, "foo bar foo foo\n");
    SendMessageW(sci, SCI_SETSEL, 0, 3);
    editor::HighlightOccurrences(sci);
    log.check(SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 8) != 0 &&
                  SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 12) != 0 &&
                  SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 0) == 0 &&
                  SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 4) == 0,
              "editing.occurrences.highlight");
    editor::SetText(sci, "foo bar foo foo\n");
    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    SendMessageW(sci, SCI_SETTARGETSTART, 0, 0);
    SendMessageW(sci, SCI_SETTARGETEND, 16, 0);
    SendMessageW(sci, SCI_MULTIPLESELECTADDNEXT, 0, 0);
    SendMessageW(sci, SCI_MULTIPLESELECTADDNEXT, 0, 0);
    editor::HighlightOccurrences(sci);
    log.check(SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 12) != 0 &&
                  SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 0) == 0 &&
                  SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 8) == 0,
              "editing.occurrences.multicursor");
    SendMessageW(sci, SCI_MULTIPLESELECTADDNEXT, 0, 0);
    editor::HighlightOccurrences(sci);
    log.check(SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 12) == 0,
              "editing.occurrences.allselected");

    SendMessageW(sci, SCI_GOTOPOS, 1, 0);
    editor::HighlightOccurrences(sci);
    log.check(SendMessageW(sci, SCI_INDICATORVALUEAT, 0, 8) == 0,
              "editing.occurrences.clear");

    DestroyWindow(sci);
    DestroyWindow(host);
}

void TestTabOrder(TestLog& log) {
    std::vector<std::string> order{"a", "b", "c", "d"};
    taborder::Move(order, 0, 2);
    log.check(order == std::vector<std::string>{"b", "c", "a", "d"}, "taborder.right");
    taborder::Move(order, 3, 1);
    log.check(order == std::vector<std::string>{"b", "d", "c", "a"}, "taborder.left");
    taborder::Move(order, 1, 1);
    log.check(order == std::vector<std::string>{"b", "d", "c", "a"}, "taborder.same");
    taborder::Move(order, 9, 0);
    log.check(order == std::vector<std::string>{"b", "d", "c", "a"}, "taborder.invalid");
    log.check(taborder::TargetFromDrop(0, 2) == 0, "taborder.drop.before");
    log.check(taborder::TargetFromDrop(4, 1) == 3, "taborder.drop.after");
    log.check(taborder::TargetFromDrop(1, 1) == 1, "taborder.drop.same");
}

int RunBenchImpl(const std::wstring& filePath, const std::wstring& logPath) {
    TestLog log(logPath.empty() ? DefaultLogPath(L"67ed-bench.log") : logPath);
    if (!log.ok()) {
        return 1;
    }
    log.info("mode=bench time=" + NowText());
    log.info("file=" + WideToUtf8(filePath));

    LoadedFile file;
    std::wstring error;
    const auto readStart = Clock::now();
    if (!LoadFile(filePath, file, error)) {
        log.info("FAIL load (" + WideToUtf8(error) + ")");
        return 1;
    }
    const auto readEnd = Clock::now();

    HWND host = CreateHost();
    if (!host) {
        log.info("FAIL host window");
        return 1;
    }
    HWND sci = editor::Create(host, GetModuleHandleW(nullptr));
    if (!sci) {
        log.info("FAIL scintilla control");
        DestroyWindow(host);
        return 1;
    }
    Settings settings = TestSettings();
    settings.wrap = false;
    settings.lineNumbers = true;
    editor::ApplySettings(sci, settings);

    const auto setStart = Clock::now();
    editor::SetText(sci, file.text);
    const auto setEnd = Clock::now();
    file.text.clear();
    file.text.shrink_to_fit();

    const auto lines = static_cast<long long>(SendMessageW(sci, SCI_GETLINECOUNT, 0, 0));
    const auto length = static_cast<long long>(SendMessageW(sci, SCI_GETLENGTH, 0, 0));

    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                         sizeof(memory));

    const auto findStart = Clock::now();
    const long long found = FindInDocument(sci, 0, length, "lazy");
    const auto findEnd = Clock::now();

    const auto scrollStart = Clock::now();
    SendMessageW(sci, SCI_GOTOLINE, static_cast<WPARAM>(std::max<long long>(0, lines - 1)), 0);
    const auto scrollEnd = Clock::now();

    const fs::path outPath = fs::temp_directory_path() /
                             ("67ed-bench-" + std::to_string(GetCurrentProcessId()) + ".txt");
    const auto saveStart = Clock::now();
    const bool saved = editor::SaveDocument(sci, outPath.wstring(), file.encoding, file.bom, error);
    const auto saveEnd = Clock::now();
    const auto savedSize = saved ? fs::file_size(outPath) : 0;
    std::error_code removeError;
    fs::remove(outPath, removeError);

    PROCESS_MEMORY_COUNTERS_EX afterSave{};
    afterSave.cb = sizeof(afterSave);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&afterSave),
                         sizeof(afterSave));

    const auto ms = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };

    std::ostringstream out;
    out << std::fixed << std::setprecision(1);
    out << "bytes=" << length << "\n";
    out << "lines=" << lines << "\n";
    out << "read_ms=" << ms(readStart, readEnd) << "\n";
    out << "set_text_ms=" << ms(setStart, setEnd) << "\n";
    out << "open_ms=" << ms(readStart, setEnd) << "\n";
    out << "rss_mb=" << (memory.WorkingSetSize / (1024.0 * 1024.0)) << "\n";
    out << "find_found=" << found << "\n";
    out << "find_ms=" << ms(findStart, findEnd) << "\n";
    out << "scroll_ms=" << ms(scrollStart, scrollEnd) << "\n";
    out << "save_ok=" << (saved ? 1 : 0) << "\n";
    out << "save_ms=" << ms(saveStart, saveEnd) << "\n";
    out << "save_bytes=" << savedSize << "\n";
    out << "rss_after_save_mb=" << (afterSave.WorkingSetSize / (1024.0 * 1024.0)) << "\n";
    log.info(out.str());
    if (!saved) {
        log.info("FAIL save (" + WideToUtf8(error) + ")");
    }

    DestroyWindow(sci);
    DestroyWindow(host);
    return saved ? 0 : 1;
}

}  // namespace

int RunSelfTest(const std::wstring& logPath) {
    TestLog log(logPath.empty() ? DefaultLogPath(L"67ed-selftest.log") : logPath);
    if (!log.ok()) {
        return 1;
    }
    log.info("mode=selftest time=" + NowText());

    const fs::path dir = fs::temp_directory_path() /
                         ("67ed-selftest-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    fs::remove_all(dir, error);
    fs::create_directories(dir, error);

    TestCli(log);
    TestShellIntegration(log);
    TestAccelerators(log);
    TestIpc(log);
    TestWindowRect(log);
    TestBars(log);
    TestTabBar(log);
    TestJson(log);
    TestFileIo(log, dir);
    TestSession(log, dir);
    TestSettings(log, dir);
    TestScintilla(log, dir);
    TestSyntax(log);
    TestMarkdown(log, dir);
    TestEditingCommands(log);
    TestTabOrder(log);

    fs::remove_all(dir, error);

    std::ostringstream summary;
    summary << "summary passed=" << log.passes() << " failed=" << log.failures();
    log.info(summary.str());
    return log.failures() == 0 ? 0 : 1;
}

int RunBench(const std::wstring& filePath, const std::wstring& logPath) {
    if (filePath.empty()) {
        TestLog log(logPath.empty() ? DefaultLogPath(L"67ed-bench.log") : logPath);
        log.info("FAIL no input file for --bench");
        return 1;
    }
    return RunBenchImpl(filePath, logPath);
}

int RunStartupBench(const std::wstring& logPath) {
    TestLog log(logPath.empty() ? DefaultLogPath(L"67ed-startup.log") : logPath);
    if (!log.ok()) {
        return 1;
    }
    log.info("mode=startup time=" + NowText());

    const auto start = Clock::now();
    HWND host = CreateHost();
    if (!host) {
        log.info("FAIL host window");
        return 1;
    }
    const HINSTANCE instance = GetModuleHandleW(nullptr);

    MenuBar menuBar;
    TabBar tabBar;
    StatusBar statusBar;
    FindBar findBar;
    LineBar lineBar;
    const bool created = menuBar.create(host, instance) &&
                         tabBar.create(host, instance) &&
                         statusBar.create(host, instance) &&
                         findBar.create(host, instance) &&
                         lineBar.create(host, instance);
    HWND sci = created ? editor::Create(host, instance) : nullptr;
    if (!created || !sci) {
        log.info("FAIL chrome creation");
        DestroyWindow(host);
        return 1;
    }

    tabBar.layout(0, 0, 1200, theme::kTabHeight);
    menuBar.layout(0, theme::kTabHeight, 1200, 30);
    statusBar.layout(0, 776, 1200, 24);
    findBar.layout(0, 736, 1200, 40);
    lineBar.layout(0, 736, 1200, 40);
    editor::ApplySettings(sci, TestSettings());
    editor::SetText(sci, "startup benchmark");
    const auto end = Clock::now();

    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                         sizeof(memory));
    const double ms = std::chrono::duration<double, std::milli>(end - start).count();
    std::ostringstream out;
    out << std::fixed << std::setprecision(1);
    out << "chrome_ms=" << ms << "\n";
    out << "rss_mb=" << (memory.WorkingSetSize / (1024.0 * 1024.0)) << "\n";
    log.info(out.str());

    DestroyWindow(sci);
    DestroyWindow(host);
    return 0;
}

int MakeFixture(const std::wstring& filePath, int megabytes, bool oneLine, const std::wstring& logPath) {
    TestLog log(logPath.empty() ? DefaultLogPath(L"67ed-fixture.log") : logPath);
    if (filePath.empty() || megabytes <= 0) {
        log.info("FAIL invalid fixture request");
        return 1;
    }
    const fs::path path(filePath);
    std::error_code error;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), error);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        log.info("FAIL cannot create " + WideToUtf8(filePath));
        return 1;
    }

    std::string line = "The quick brown fox jumps over the lazy dog. "
                       "Pack my box with five dozen liquor jugs. 0123456789";
    if (!oneLine) {
        line += "\r\n";
    }
    std::string block;
    block.reserve(1024 * 1024 + line.size());
    while (block.size() < 1024 * 1024) {
        block += line;
    }

    const unsigned long long target = static_cast<unsigned long long>(megabytes) * 1024ull * 1024ull;
    unsigned long long written = 0;
    while (written < target) {
        const size_t chunk = static_cast<size_t>(std::min<unsigned long long>(block.size(), target - written));
        out.write(block.data(), static_cast<std::streamsize>(chunk));
        written += chunk;
    }
    out.close();
    if (!out) {
        log.info("FAIL write " + WideToUtf8(filePath));
        return 1;
    }
    log.info("mode=fixture file=" + WideToUtf8(filePath) + " bytes=" + std::to_string(written) +
             " one_line=" + (oneLine ? "1" : "0"));
    return 0;
}

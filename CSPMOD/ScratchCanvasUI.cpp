#include "ScratchCanvasUI.h"
#include <dlgs.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>
#include <algorithm>
#include <cwctype>
#include <thread>
#include <fstream>
#include <vector>

#pragma comment(lib, "windowsapp.lib")

namespace ScratchCanvasUI
{
namespace
{
using Words = std::vector<std::wstring>;
struct Word
{
    std::wstring text;
    RECT rect;
};
struct Label
{
    HWND window{};
    POINT point{};
};

std::wstring Compact(std::wstring_view s)
{
    std::wstring out;
    for (auto c : s)
        if (!iswspace(c) && c != L'&')
            out += static_cast<wchar_t>(towlower(c));
    return out;
}

std::wstring Caption(HWND window)
{
    wchar_t text[1024]{};
    GetWindowTextW(window, text, _countof(text));
    return text;
}

bool IsHostWindow(HWND owner, HWND window)
{
    return window && GetAncestor(window, GA_ROOTOWNER) == GetAncestor(owner, GA_ROOTOWNER) &&
           GetWindowThreadProcessId(window, nullptr) == GetWindowThreadProcessId(owner, nullptr);
}

// PAINT's Windows menus are custom windows in some releases. Read actual
// visible labels instead of relying on row numbers, screen coordinates or
// rebindable shortcuts. OCR runs in an MTA and sees only the host's client.
std::vector<Word> ReadWords(HWND window, RECT area, int scale = 1)
{
    const int w = area.right - area.left, h = area.bottom - area.top;
    if (w <= 0 || h <= 0 || w > 10000 || h > 5000)
        return {};
    HDC src = GetDC(window);
    if (!src)
        return {};
    HDC dc = CreateCompatibleDC(src);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void *bits{};
    HBITMAP bitmap = CreateDIBSection(src, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    std::vector<uint8_t> pixels;
    if (dc && bitmap && bits)
    {
        auto old = SelectObject(dc, bitmap);
        if (BitBlt(dc, 0, 0, w, h, src, area.left, area.top, SRCCOPY))
        {
            GdiFlush();
            auto first = static_cast<uint8_t *>(bits);
            pixels.assign(first, first + size_t(w) * h * 4);
        }
        SelectObject(dc, old);
    }
    if (bitmap)
        DeleteObject(bitmap);
    if (dc)
        DeleteDC(dc);
    ReleaseDC(window, src);
    if (pixels.empty())
        return {};
    if (scale > 1)
    {
        if (w * scale > 4000 || h * scale > 4000) return {};
        std::vector<uint8_t> enlarged(size_t(w) * h * scale * scale * 4);
        for (int y = 0; y < h * scale; ++y)
            for (int x = 0; x < w * scale; ++x)
                memcpy(&enlarged[(size_t(y) * w * scale + x) * 4],
                       &pixels[(size_t(y / scale) * w + x / scale) * 4], 4);
        pixels = std::move(enlarged);
    }
    // The VC runtime bundled with PAINT 3.0.7 predates the mutex ABI
    // used by MSVC's async task scheduler. Join a plain worker instead.
    std::vector<Word> words;
    std::thread worker([&, w = w * scale, h = h * scale] {
      try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        struct Apartment
        {
            ~Apartment()
            {
                winrt::uninit_apartment();
            }
        } apartment;
        using namespace winrt::Windows;
        auto engine = Media::Ocr::OcrEngine::TryCreateFromUserProfileLanguages();
        if (!engine || unsigned(w) > engine.MaxImageDimension() || unsigned(h) > engine.MaxImageDimension())
            return;
        Storage::Streams::DataWriter writer;
        writer.WriteBytes(pixels);
        auto image = Graphics::Imaging::SoftwareBitmap::CreateCopyFromBuffer(
            writer.DetachBuffer(), Graphics::Imaging::BitmapPixelFormat::Bgra8, w, h,
            Graphics::Imaging::BitmapAlphaMode::Ignore);
        auto result = engine.RecognizeAsync(image).get();
        for (const auto &line : result.Lines())
            for (const auto &word : line.Words())
            {
                const auto bounds = word.BoundingRect();
                RECT r{area.left + LONG((bounds.X) / scale), area.top + LONG((bounds.Y) / scale),
                       area.left + LONG((bounds.X + bounds.Width) / scale), area.top + LONG((bounds.Y + bounds.Height) / scale)};
                words.push_back({Compact(word.Text().c_str()), r});
            }
      } catch (...) { words.clear(); }
    });
    worker.join();
    return words;
}

bool MatchAtScale(HWND hwnd, RECT area, const Words &labels, bool inMenu, Label &out, int scale)
{
    const auto words = ReadWords(hwnd, area, scale);
    const LONG gap = MulDiv(14, GetDpiForWindow(hwnd), 96);
    for (size_t i = 0; i < words.size(); ++i)
    {
        auto bounds = words[i].rect;
        std::wstring s;
        for (size_t j = i; j < words.size(); ++j)
        {
            const auto &r = words[j].rect;
            if (j != i && (r.left < bounds.right - 2 || r.left > bounds.right + gap ||
                           abs((r.top + r.bottom) - (bounds.top + bounds.bottom)) > (r.bottom - r.top)))
                break;
            s += words[j].text;
            bounds.right = r.right;
            for (const auto &name : labels)
            {
                if (s != name && !(s.size() > name.size() && s.compare(0, name.size(), name) == 0 &&
                                   (s[name.size()] == L'(' || s[name.size()] == L'（')))
                    continue;
                // Exclude matches in the middle of longer command names.
                if (inMenu && i && words[i - 1].rect.right <= words[i].rect.left &&
                    words[i].rect.left - words[i - 1].rect.right < gap &&
                    abs(words[i - 1].rect.top - words[i].rect.top) < gap / 2)
                    continue;
                if (inMenu && j + 1 < words.size())
                {
                    const auto &next = words[j + 1];
                    if (next.rect.left >= bounds.right && next.rect.left - bounds.right < gap &&
                        abs(next.rect.top - bounds.top) < gap / 2 && !next.text.empty() &&
                        next.text[0] != L'(' && next.text[0] != L'（' && next.text[0] != L'…' &&
                        next.text[0] != L'.')
                        continue;
                }
                out = {hwnd, {(bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2}};
                return true;
            }
        }
    }
    return false;
}

bool Match(HWND hwnd, RECT area, const Words &labels, bool inMenu, Label &out)
{
    const int firstScale = inMenu ? 1 : 3;
    const int secondScale = inMenu ? 3 : 1;
    return MatchAtScale(hwnd, area, labels, inMenu, out, firstScale) ||
           MatchAtScale(hwnd, area, labels, inMenu, out, secondScale);
}

bool Click(const Label &l, bool hover = false)
{
    POINT screen = l.point;
    ClientToScreen(l.window, &screen);
    HWND window = WindowFromPoint(screen);
    if (!window || (window != l.window && !IsChild(l.window, window)))
        return false;
    POINT local = screen;
    ScreenToClient(window, &local);
    const LPARAM p = MAKELPARAM(local.x, local.y);
    if (!PostMessageW(window, WM_MOUSEMOVE, 0, p))
        return false;
    if (!hover)
    {
        if (!PostMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, p))
            return false;
        return PostMessageW(window, WM_LBUTTONUP, 0, p) != FALSE;
    }
    return true;
}

std::vector<HWND> Popups(HWND owner)
{
    struct Found
    {
        HWND owner;
        std::vector<HWND> windows;
    } found{owner, {}};
    EnumThreadWindows(
        GetWindowThreadProcessId(owner, nullptr),
        [](HWND w, LPARAM arg) -> BOOL {
            auto &f = *reinterpret_cast<Found *>(arg);
            if (w != f.owner && IsWindowVisible(w) && IsHostWindow(f.owner, w))
                f.windows.push_back(w);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found.windows;
}

bool MenuItem(HWND owner, POINT anchor, const Words &names, const std::vector<HWND> &exclude, Label &result)
{
    auto windows = Popups(owner);
    for (auto w : windows)
    {
        if (std::find(exclude.begin(), exclude.end(), w) != exclude.end())
            continue;
        RECT r{};
        GetWindowRect(w, &r);
        // Limit recognition to the dropdown which opened at this menu.
        const int margin = MulDiv(75, GetDpiForWindow(owner), 96);
        if (r.left > anchor.x + margin || r.right < anchor.x - margin || r.top > anchor.y + margin ||
            r.bottom < anchor.y)
            continue;
        GetClientRect(w, &r);
        if (Match(w, r, names, true, result))
            return true;
    }
    return false;
}

POINT ScreenPoint(Label l)
{
    ClientToScreen(l.window, &l.point);
    return l.point;
}
} // namespace

bool Wait(const std::function<bool()> &ready, DWORD timeoutMs)
{
    const auto start = GetTickCount64();
    for (;;)
    {
        if (ready())
            return true;
        if (GetTickCount64() - start >= timeoutMs)
            return false;
        MsgWaitForMultipleObjectsEx(0, nullptr, 35, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg{};
        for (int n = 0; n < 64 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++n)
        {
            if (msg.message == WM_QUIT)
            {
                PostQuitMessage(int(msg.wParam));
                return false;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

bool CanEdit(HWND owner)
{
    return IsWindow(owner) && IsWindowEnabled(owner) && IsHostWindow(owner, GetForegroundWindow()) &&
           !OwnedDialog(owner);
}

enum class MenuCommand
{
    SaveClipCopy,
    OpenClip,
    SelectAll,
    Deselect,
    Copy,
    Close,
    Paste,
    DeleteLayers,
    RenameLayer
};

static bool SetDialogFilename(HWND, const std::filesystem::path &);
static bool DiscardScratch(HWND);

struct MenuAction
{
    HWND owner;
    MenuCommand cmd;
    std::function<bool()> valid;
    std::filesystem::path path;
    std::wstring stem;
    Words header, item;
    Label top{}, entry{};
    int phase = 0;
    ULONGLONG started = GetTickCount64();
    bool done = false, ok = false;
    std::vector<HWND> priorPopups;
    std::wstring newName;
};
static thread_local MenuAction *action = nullptr;

// PAINT opens this dialog with the full old name selected. Some releases
// use a native edit control, others handle Unicode input in the dialog.
static bool FillLayerName(HWND dialog, const std::wstring &name)
{
    HWND focus = GetFocus();
    if (!focus || (focus != dialog && !IsChild(dialog, focus) &&
        GetAncestor(focus, GA_ROOT) != dialog))
        return false;
    wchar_t cls[64]{};
    GetClassNameW(focus, cls, _countof(cls));
    if (!_wcsicmp(cls, L"Edit"))
    {
        SendMessageW(focus, EM_SETSEL, 0, -1);
        SendMessageW(focus, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(name.c_str()));
        return Caption(focus) == name;
    }
    if (name.empty())
        SendMessageW(focus, WM_CHAR, VK_BACK, 1);
    else
        for (wchar_t ch : name)
            SendMessageW(focus, WM_CHAR, ch, 1);
    return true;
}

static void CALLBACK Advance(HWND, UINT, UINT_PTR, DWORD)
{
    if (!action || action->done)
        return;
    auto &a = *action;
    try
    {
        // A successful paste changes the active layer. Test its destination
        // immediately before dispatch, not while waiting for the menu to close.
        if (a.cmd == MenuCommand::Close && a.phase == 3 && !a.valid() && CanEdit(a.owner))
        {
            a.done = true;
            a.ok = true;
            return;
        }
        if ((a.phase != 4 && !a.valid()) || GetTickCount64() - a.started > 12000)
        {
            a.done = true;
            // A PAINT dropdown can own a nested message loop. Dismiss only
            // the popup we opened, never type Escape into a document/dialog.
            if (a.phase > 0 && a.phase < 3)
            {
                for (auto w : Popups(a.owner))
                {
                    if (w != a.entry.window &&
                        std::find(a.priorPopups.begin(), a.priorPopups.end(), w) != a.priorPopups.end())
                        continue;
                    if (OwnedDialog(a.owner))
                        break;
                    PostMessageW(w, WM_CANCELMODE, 0, 0);
                    PostMessageW(w, WM_KEYDOWN, VK_ESCAPE, 1);
                }
            }
            return;
        }
        if (a.phase == 0)
        {
            if (!CanEdit(a.owner))
                return;
            RECT r{};
            GetClientRect(a.owner, &r);
            r.right = (std::min)(r.right, LONG(MulDiv(1150, GetDpiForWindow(a.owner), 96)));
            r.bottom = (std::min)(r.bottom, LONG(MulDiv(68, GetDpiForWindow(a.owner), 96)));
            if (!Match(a.owner, r, a.header, false, a.top))
            {
                a.done = true;
                return;
            }
            a.priorPopups = Popups(a.owner);
            ++a.phase;
            if (!a.valid() || !Click(a.top))
                a.done = true;
            return;
        }
        if (a.phase == 1)
        {
            if (!MenuItem(a.owner, ScreenPoint(a.top), a.item, a.priorPopups, a.entry))
                return;
            if (!a.valid())
            {
                a.done = true;
                return;
            }
            if (a.cmd == MenuCommand::SaveClipCopy || a.cmd == MenuCommand::RenameLayer)
            {
                ++a.phase;
                a.priorPopups.push_back(a.entry.window);
                if (!Click(a.entry))
                    a.done = true;
            }
            else
            {
                a.phase = 3;
                if (!Click(a.entry))
                {
                    a.done = true;
                    return;
                }
                if (a.cmd != MenuCommand::Close && a.cmd != MenuCommand::OpenClip)
                    a.phase = 4;
            }
            return;
        }
        if (a.phase == 2)
        {
            RECT r{};
            GetWindowRect(a.entry.window, &r);
            const Words submenu = a.cmd == MenuCommand::RenameLayer
                ? Words{L"重命名图层", L"更改图层名称", L"changelayername", L"レイヤー名の変更"}
                : Words{L".clip", L"．clip"};
            Label item;
            if (!MenuItem(a.owner, {r.right, ScreenPoint(a.entry).y}, submenu, a.priorPopups, item))
                return;
            a.phase = 3;
            if (!a.valid() || !Click(item))
                a.done = true;
            return;
        }
        if (a.phase == 3)
        {
            if (a.cmd == MenuCommand::RenameLayer)
            {
                for (HWND w : Popups(a.owner))
                {
                    if (std::find(a.priorPopups.begin(), a.priorPopups.end(), w) != a.priorPopups.end())
                        continue;
                    const Words titles{L"重命名图层", L"更改图层名称", L"changelayername", L"レイヤー名の変更"};
                    if (std::find(titles.begin(), titles.end(), Compact(Caption(w))) == titles.end())
                        continue;
                    RECT r{};
                    GetClientRect(w, &r);
                    Label ok;
                    if (!Match(w, r, {L"确定", L"ok"}, false, ok) || !a.valid() ||
                        !FillLayerName(w, a.newName))
                        continue;
                    a.ok = Click(ok);
                    a.done = true;
                    return;
                }
                return;
            }
            auto dlg = OwnedDialog(a.owner);
            if (dlg && (a.cmd == MenuCommand::SaveClipCopy || a.cmd == MenuCommand::OpenClip))
            {
                if (SetDialogFilename(dlg, a.path))
                {
                    a.ok = true;
                    a.done = true;
                }
                else
                {
                    PostMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
                    a.done = true;
                }
                return;
            }
            if (a.cmd == MenuCommand::Close)
            {
                if (dlg && ShowsDocument(a.owner, a.stem) && DiscardScratch(dlg))
                {
                    a.ok = true;
                    a.done = true;
                    return;
                }
                // PAINT also uses a custom save-changes dialog.
                for (auto w : Popups(a.owner))
                {
                    if (w == a.entry.window ||
                        std::find(a.priorPopups.begin(), a.priorPopups.end(), w) != a.priorPopups.end())
                        continue;
                    RECT r{};
                    GetClientRect(w, &r);
                    if (!ShowsDocument(a.owner, a.stem) || r.right < 120 || r.bottom < 60)
                        continue;
                    Label discard, cancel;
                    if (Match(w, r, {L"取消", L"cancel", L"キャンセル"}, false, cancel) &&
                        Match(w, r, {L"不保存", L"否", L"don'tsave", L"no", L"保存しない"}, false, discard))
                    {
                        a.ok = Click(discard);
                        a.done = true;
                        return;
                    }
                }
            }
        }
        if (a.phase == 4 && (!IsWindow(a.entry.window) || !IsWindowVisible(a.entry.window)))
        {
            a.ok = true;
            a.done = true;
        }
    }
    catch (...)
    {
        a.done = true;
    }
}

static bool Pick(HWND owner, MenuCommand cmd, std::function<bool()> valid,
                 const std::filesystem::path &path = {}, const std::wstring &stem = {},
                 const std::wstring &newName = {})
{
    if (action || !CanEdit(owner) || !valid())
        return false;
    const bool file =
        cmd == MenuCommand::SaveClipCopy || cmd == MenuCommand::OpenClip || cmd == MenuCommand::Close;
    const bool select = cmd == MenuCommand::Deselect || cmd == MenuCommand::SelectAll;
    const bool layer = cmd == MenuCommand::DeleteLayers || cmd == MenuCommand::RenameLayer;
    Words header = layer ? Words{L"图层", L"layer", L"レイヤー"} : file ? Words{L"文件", L"file", L"ファイル"}
                   : select ? Words{L"选择范围", L"选择", L"select", L"選択範囲"}
                            : Words{L"编辑", L"edit", L"編集"};
    Words item;
    switch (cmd)
    {
    case MenuCommand::RenameLayer:
        item = {L"图层设置", L"layersettings", L"レイヤー設定"};
        break;
    case MenuCommand::DeleteLayers:
        item = {L"删除图层", L"deletelayer", L"deletelayers", L"レイヤーを削除"};
        break;
    case MenuCommand::OpenClip:
        item = {L"打开", L"open", L"開く"};
        break;
    case MenuCommand::SaveClipCopy:
        item = {L"保存为副本", L"saveduplicate", L"複製を保存"};
        break;
    case MenuCommand::SelectAll:
        item = {L"全选", L"全部选择", L"selectall", L"すべてを選択"};
        break;
    case MenuCommand::Deselect:
        item = {L"取消选择", L"取消选区", L"取消选择范围", L"解除选择", L"deselect", L"選択を解除"};
        break;
    case MenuCommand::Copy:
        item = {L"复制", L"拷贝", L"copy", L"コピー"};
        break;
    case MenuCommand::Paste:
        item = {L"粘贴", L"paste", L"貼り付け"};
        break;
    case MenuCommand::Close:
        item = {L"关闭", L"close", L"閉じる"};
        break;
    }
    MenuAction current{owner, cmd, std::move(valid), path, stem, std::move(header), std::move(item)};
    current.newName = newName;
    action = &current;
    const auto timer = SetTimer(nullptr, 0, 110, Advance);
    struct Release
    {
        UINT_PTR timer;
        ~Release()
        {
            if (timer)
                KillTimer(nullptr, timer);
            action = nullptr;
        }
    } guard{timer};
    if (!timer)
        return false;
    Wait([&] { return current.done; }, 14000);
    if (!current.ok)
    {
        std::error_code ec;
        auto path = std::filesystem::temp_directory_path(ec);
        if (!ec) std::ofstream(path / "CSPMOD-last-menu-error.txt")
            << "command=" << int(cmd) << " phase=" << current.phase << "\n";
    }
    return current.ok;
}

bool RenameLayer(HWND owner, const std::wstring &name, const std::function<bool()> &stillSelected)
{
    return Pick(owner, MenuCommand::RenameLayer, stillSelected, {}, {}, name);
}

bool SaveCopy(HWND owner, const std::filesystem::path &file, const std::function<bool()> &valid)
{
    return Pick(owner, MenuCommand::SaveClipCopy, valid, file);
}

bool CloseScratch(HWND owner, const std::wstring &stem, const std::function<bool()> &valid)
{
    return Pick(owner, MenuCommand::Close, valid, {}, stem);
}

bool Invoke(HWND owner, Command cmd, const std::function<bool()> &valid)
{
    const auto menu = cmd == Command::DeleteLayers ? MenuCommand::DeleteLayers : cmd == Command::Copy        ? MenuCommand::Copy
                      : cmd == Command::Paste     ? MenuCommand::Paste
                      : cmd == Command::SelectAll ? MenuCommand::SelectAll
                                                  : MenuCommand::Deselect;
    return Pick(owner, menu, valid);
}

HWND OwnedDialog(HWND owner)
{
    for (auto w : Popups(owner))
    {
        wchar_t cls[80]{};
        GetClassNameW(w, cls, _countof(cls));
        if (wcscmp(cls, L"#32770") == 0)
            return w;
    }
    return nullptr;
}

static bool SetDialogFilename(HWND dialog, const std::filesystem::path &file)
{
    // Scope the edit to the common file dialog's filename control. The folder
    // address/search boxes are also Edit controls in the Explorer dialog.
    HWND combo = GetDlgItem(dialog, cmb13);
    if (!combo)
        combo = GetDlgItem(dialog, edt1);
    HWND edit = nullptr;
    if (combo)
    {
        wchar_t cls[40]{};
        GetClassNameW(combo, cls, _countof(cls));
        if (!_wcsicmp(cls, L"Edit"))
            edit = combo;
        else
            EnumChildWindows(
                combo,
                [](HWND w, LPARAM p) -> BOOL {
                    wchar_t c[30]{};
                    GetClassNameW(w, c, _countof(c));
                    if (_wcsicmp(c, L"Edit"))
                        return TRUE;
                    *reinterpret_cast<HWND *>(p) = w;
                    return FALSE;
                },
                reinterpret_cast<LPARAM>(&edit));
    }
    if (!edit)
    {
        // The Vista-style IFileDialog nests its "File name" edit below a
        // DirectUI host. Explorer assigns that specific edit ID 1001.
        EnumChildWindows(
            dialog,
            [](HWND w, LPARAM p) -> BOOL {
                wchar_t cls[30]{};
                GetClassNameW(w, cls, _countof(cls));
                if (_wcsicmp(cls, L"Edit") || GetDlgCtrlID(w) != 1001 || !IsWindowVisible(w))
                    return TRUE;
                *reinterpret_cast<HWND *>(p) = w;
                return FALSE;
            },
            reinterpret_cast<LPARAM>(&edit));
    }
    if (!edit || !GetDlgItem(dialog, IDOK) || !SetWindowTextW(edit, file.c_str()) ||
        Caption(edit) != file.native())
        return false;
    return PostMessageW(dialog, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED),
                        reinterpret_cast<LPARAM>(GetDlgItem(dialog, IDOK))) != FALSE;
}

static bool DiscardScratch(HWND dialog)
{
    HWND discard{};
    EnumChildWindows(
        dialog,
        [](HWND w, LPARAM p) -> BOOL {
            auto text = Compact(Caption(w));
            if (text == L"否(n)" || text == L"否" || text == L"不保存" || text == L"不保存(n)" ||
                text == L"no" || text == L"don'tsave" || text == L"保存しない" || text == L"いいえ(n)")
            {
                *reinterpret_cast<HWND *>(p) = w;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&discard));
    if (!discard)
        return false;
    return PostMessageW(discard, BM_CLICK, 0, 0) != FALSE;
}

bool Open(HWND owner, const std::filesystem::path &file, const std::function<bool()> &valid)
{
    return Pick(owner, MenuCommand::OpenClip, valid, file);
}

bool ShowsDocument(HWND owner, const std::wstring &stem)
{
    if (Caption(owner).find(stem) != std::wstring::npos)
        return true;
    RECT r{};
    GetClientRect(owner, &r);
    r.bottom = (std::min)(r.bottom, LONG(MulDiv(38, GetDpiForWindow(owner), 96)));
    std::wstring title;
    for (const auto &word : ReadWords(owner, r))
        title += word.text;
    return title.find(Compact(stem)) != std::wstring::npos;
}
} // namespace ScratchCanvasUI

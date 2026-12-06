#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <algorithm>
#include <cwctype>
#include "plugin2.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
namespace fs = std::filesystem;

static const wchar_t* kWindowClass = L"AviUtl2AliasManagerWindow";
static const wchar_t* kWindowTitle = L"エイリアス一覧";
static const int kSearchId = 1001;
static const int kListId = 1002;
static const int kEditorId = 1003;
static const int kInsertId = 1004;
static const int kReloadId = 1005;
static const int kSaveId = 1006;
static const int kDuplicateId = 1007;
static const int kRenameId = 1008;
struct AliasEntry {
    fs::path path;
    std::wstring name;
    std::wstring extension;
    std::string data;
};

static HINSTANCE g_instance = nullptr;
static HWND g_window = nullptr;
static HWND g_search = nullptr;
static HWND g_list = nullptr;
static HWND g_editor = nullptr;
static HWND g_insert = nullptr;
static HWND g_save = nullptr;
static HWND g_duplicate = nullptr;
static HWND g_rename = nullptr;
static HWND g_reload = nullptr;
static EDIT_HANDLE* g_edit = nullptr;
static std::vector<AliasEntry> g_entries;
static std::vector<size_t> g_visible;
static std::string g_selectedData;
static std::wstring utf8_to_wide(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring result(n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), n);
    return result;
}

static std::string wide_to_utf8(const std::wstring& value) {
    if (value.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string result(n, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), n, nullptr, nullptr);
    return result;
}

static std::string read_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

static std::vector<fs::path> alias_roots() {
    std::vector<fs::path> roots;
    PWSTR programData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &programData))) {
        roots.emplace_back(fs::path(programData) / L"aviutl2" / L"Alias");
        CoTaskMemFree(programData);
    }
    PWSTR appData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData))) {
        roots.emplace_back(fs::path(appData) / L"aviutl2" / L"Alias");
        CoTaskMemFree(appData);
    }
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(g_instance, module, MAX_PATH);
    roots.emplace_back(fs::path(module).parent_path() / L"Alias");
    return roots;
}

static void collect_aliases() {
    g_entries.clear();
    for (const auto& root : alias_roots()) {
        std::error_code ec;
        if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) continue;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            auto ext = it->path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), towlower);
            if (ext != L".object" && ext != L".effect") continue;
            auto data = read_file(it->path());
            if (data.empty()) continue;
            AliasEntry entry;
            entry.path = it->path();
            entry.name = it->path().stem().wstring();
            entry.extension = ext;
            entry.data = std::move(data);
            g_entries.push_back(std::move(entry));
        }
    }
    std::sort(g_entries.begin(), g_entries.end(), [](const AliasEntry& a, const AliasEntry& b) {
        return a.name < b.name;
    });
}

static std::wstring alias_summary(const AliasEntry& entry) {
    std::wstring result;
    std::string line;
    size_t pos = 0;
    int shown = 0;
    while (pos < entry.data.size() && shown < 14) {
        size_t end = entry.data.find_first_of("\r\n", pos);
        if (end == std::string::npos) end = entry.data.size();
        line.assign(entry.data.data() + pos, end - pos);
        pos = end + 1;
        while (pos < entry.data.size() && (entry.data[pos] == '\r' || entry.data[pos] == '\n')) ++pos;
        if (line.empty()) continue;
        auto wide = utf8_to_wide(line);
        if (wide.empty()) continue;
        if (wide.size() > 64) wide.resize(64);
        result += wide;
        result += L"\r\n";
        ++shown;
    }
    if (result.empty()) result = L"エイリアスの内容を表示できません。";
    return result;
}

static void update_selection() {
    g_selectedData.clear();
    int selected = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (selected < 0 || static_cast<size_t>(selected) >= g_visible.size()) {
        EnableWindow(g_insert, FALSE);
        EnableWindow(g_save, FALSE);
        EnableWindow(g_duplicate, FALSE);
        EnableWindow(g_rename, FALSE);
        SetWindowTextW(g_editor, L"");
        return;
    }
    const auto& entry = g_entries[g_visible[selected]];
    g_selectedData = entry.data;
    SetWindowTextW(g_editor, utf8_to_wide(entry.data).c_str());
    EnableWindow(g_insert, entry.extension == L".object");
    EnableWindow(g_save, TRUE);
    EnableWindow(g_duplicate, TRUE);
    EnableWindow(g_rename, TRUE);
}

static void refresh_list() {
    collect_aliases();
    g_visible.clear();
    ListView_DeleteAllItems(g_list);
    wchar_t query[512]{};
    GetWindowTextW(g_search, query, 512);
    std::wstring filter(query);
    std::transform(filter.begin(), filter.end(), filter.begin(), towlower);
    for (size_t i = 0; i < g_entries.size(); ++i) {
        std::wstring name = g_entries[i].name;
        std::transform(name.begin(), name.end(), name.begin(), towlower);
        if (!filter.empty() && name.find(filter) == std::wstring::npos) continue;
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(g_visible.size());
        item.pszText = g_entries[i].name.data();
        ListView_InsertItem(g_list, &item);
        g_visible.push_back(i);
    }
    if (!g_visible.empty()) ListView_SetItemState(g_list, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    update_selection();
}

static void insert_selected() {
    if (!g_edit || !g_editor) return;
    int length = GetWindowTextLengthW(g_editor);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    GetWindowTextW(g_editor, text.data(), length + 1);
    text.resize(static_cast<size_t>(length));
    g_selectedData = wide_to_utf8(text);
    if (g_selectedData.empty()) return;
    auto* data = &g_selectedData;
    g_edit->call_edit_section_param(data, [](void* param, EDIT_SECTION* edit) {
        auto* alias = static_cast<std::string*>(param);
        if (edit && edit->info && edit->create_object_from_alias) {
            edit->create_object_from_alias(alias->c_str(), edit->info->layer, edit->info->frame, 0);
        }
    });
    SetFocus(g_list);
}

static int selected_entry_index() {
    int selected = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (selected < 0 || static_cast<size_t>(selected) >= g_visible.size()) return -1;
    return static_cast<int>(g_visible[selected]);
}

static bool choose_alias_path(const AliasEntry& entry, wchar_t* path, DWORD pathSize) {
    wcsncpy_s(path, pathSize, entry.path.c_str(), _TRUNCATE);
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_window;
    dialog.lpstrFile = path;
    dialog.nMaxFile = pathSize;
    dialog.lpstrFilter = L"エイリアス (*.object;*.effect)\0*.object;*.effect\0すべてのファイル (*.*)\0*.*\0";
    dialog.nFilterIndex = 1;
    dialog.lpstrDefExt = entry.extension.c_str() + 1;
    dialog.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT;
    return GetSaveFileNameW(&dialog) == TRUE;
}

static void duplicate_selected() {
    const int index = selected_entry_index();
    if (index < 0) return;
    const auto& entry = g_entries[static_cast<size_t>(index)];
    wchar_t target[MAX_PATH * 4]{};
    if (!choose_alias_path(entry, target, static_cast<DWORD>(std::size(target)))) return;
    std::error_code ec;
    fs::copy_file(entry.path, fs::path(target), fs::copy_options::none, ec);
    if (ec) {
        MessageBoxW(g_window, L"エイリアスを複製できませんでした。", L"Alias Manager", MB_ICONERROR);
        return;
    }
    refresh_list();
}

static void rename_selected() {
    const int index = selected_entry_index();
    if (index < 0) return;
    const auto& entry = g_entries[static_cast<size_t>(index)];
    wchar_t target[MAX_PATH * 4]{};
    if (!choose_alias_path(entry, target, static_cast<DWORD>(std::size(target)))) return;
    fs::path targetPath(target);
    if (targetPath == entry.path) return;
    std::error_code ec;
    fs::rename(entry.path, targetPath, ec);
    if (ec) {
        MessageBoxW(g_window, L"エイリアス名を変更できませんでした。", L"Alias Manager", MB_ICONERROR);
        return;
    }
    refresh_list();
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE: {
        HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        g_search = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 8, 8, 260, 26, hwnd, reinterpret_cast<HMENU>(kSearchId), nullptr, nullptr);
        g_reload = CreateWindowExW(0, L"BUTTON", L"再読み込み", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 276, 8, 92, 26, hwnd, reinterpret_cast<HMENU>(kReloadId), nullptr, nullptr);
        g_list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, 8, 42, 360, 480, hwnd, reinterpret_cast<HMENU>(kListId), nullptr, nullptr);
        g_editor = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL | WS_HSCROLL, 376, 42, 400, 480, hwnd, reinterpret_cast<HMENU>(kEditorId), nullptr, nullptr);
        g_insert = CreateWindowExW(0, L"BUTTON", L"タイムラインに追加", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 376, 530, 180, 30, hwnd, reinterpret_cast<HMENU>(kInsertId), nullptr, nullptr);
        g_save = CreateWindowExW(0, L"BUTTON", L"エイリアスを保存", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 564, 530, 180, 30, hwnd, reinterpret_cast<HMENU>(kSaveId), nullptr, nullptr);
        g_duplicate = CreateWindowExW(0, L"BUTTON", L"複製", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 8, 530, 80, 30, hwnd, reinterpret_cast<HMENU>(kDuplicateId), nullptr, nullptr);
        g_rename = CreateWindowExW(0, L"BUTTON", L"名前変更", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 96, 530, 80, 30, hwnd, reinterpret_cast<HMENU>(kRenameId), nullptr, nullptr);
        SendMessageW(g_search, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(g_reload, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(g_insert, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(g_save, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(g_duplicate, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(g_rename, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(g_list, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = const_cast<LPWSTR>(L"エイリアス");
        col.cx = 330;
        ListView_InsertColumn(g_list, 0, &col);
        refresh_list();
        return 0;
    }
    case WM_SIZE: {
        int width = LOWORD(lparam);
        int height = HIWORD(lparam);
        int leftWidth = std::max(220, std::min(380, width * 44 / 100));
        MoveWindow(g_search, 8, 8, leftWidth - 108, 26, TRUE);
        MoveWindow(g_reload, leftWidth - 92, 8, 92, 26, TRUE);
        MoveWindow(g_list, 8, 42, leftWidth - 16, height - 54, TRUE);
        MoveWindow(g_editor, leftWidth + 8, 42, width - leftWidth - 16, height - 92, TRUE);
        MoveWindow(g_insert, leftWidth + 8, height - 42, 180, 30, TRUE);
        MoveWindow(g_save, leftWidth + 196, height - 42, 180, 30, TRUE);
        MoveWindow(g_duplicate, 8, height - 42, 80, 30, TRUE);
        MoveWindow(g_rename, 96, height - 42, 80, 30, TRUE);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wparam) == kSearchId && HIWORD(wparam) == EN_CHANGE) {
            refresh_list();
            return 0;
        }
        if (LOWORD(wparam) == kReloadId) {
            refresh_list();
            return 0;
        }
        if (LOWORD(wparam) == kInsertId) {
            insert_selected();
            return 0;
        }
        if (LOWORD(wparam) == kSaveId) {
            int selected = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
            if (selected >= 0 && static_cast<size_t>(selected) < g_visible.size()) {
                const auto& entry = g_entries[g_visible[selected]];
                int length = GetWindowTextLengthW(g_editor);
                std::wstring text(static_cast<size_t>(length) + 1, L'\0');
                GetWindowTextW(g_editor, text.data(), length + 1);
                text.resize(static_cast<size_t>(length));
                auto data = wide_to_utf8(text);
                if (!data.empty()) {
                    std::ofstream stream(entry.path, std::ios::binary | std::ios::trunc);
                    if (stream) {
                        stream.write(data.data(), static_cast<std::streamsize>(data.size()));
                        g_selectedData = std::move(data);
                    }
                }
            }
            return 0;
        }
        if (LOWORD(wparam) == kDuplicateId) {
            duplicate_selected();
            return 0;
        }
        if (LOWORD(wparam) == kRenameId) {
            rename_selected();
            return 0;
        }
        break;
    case WM_NOTIFY:
        if (reinterpret_cast<LPNMHDR>(lparam)->hwndFrom == g_list && reinterpret_cast<LPNMHDR>(lparam)->code == LVN_ITEMCHANGED) {
            update_selection();
            return 0;
        }
        if (reinterpret_cast<LPNMHDR>(lparam)->hwndFrom == g_list && reinterpret_cast<LPNMHDR>(lparam)->code == NM_DBLCLK) {
            insert_selected();
            return 0;
        }
        break;
    case WM_DESTROY:
        g_window = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

static COMMON_PLUGIN_TABLE g_pluginTable = {
    L"AviUtl2AliasManager",
    L"AviUtl2 alias manager"
};

extern "C" __declspec(dllexport) DWORD RequiredVersion() {
    return 2000000;
}

extern "C" __declspec(dllexport) COMMON_PLUGIN_TABLE* GetCommonPluginTable() {
    return &g_pluginTable;
}

extern "C" __declspec(dllexport) bool InitializePlugin(DWORD version) {
    return true;
}

extern "C" __declspec(dllexport) void UninitializePlugin() {
}

extern "C" __declspec(dllexport) void RegisterPlugin(HOST_APP_TABLE* host) {
    if (!host || !host->register_window_client || !host->create_edit_handle) return;
    INITCOMMONCONTROLSEX controls{ sizeof(INITCOMMONCONTROLSEX), ICC_LISTVIEW_CLASSES };
    InitCommonControlsEx(&controls);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = window_proc;
    windowClass.hInstance = g_instance;
    windowClass.lpszClassName = kWindowClass;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassExW(&windowClass);
    g_window = CreateWindowExW(0, kWindowClass, kWindowTitle, WS_POPUP, CW_USEDEFAULT, CW_USEDEFAULT, 800, 620, nullptr, nullptr, g_instance, nullptr);
    if (!g_window) return;
    host->register_window_client(kWindowTitle, g_window);
    g_edit = host->create_edit_handle();
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_instance = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

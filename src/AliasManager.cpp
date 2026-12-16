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
#include <map>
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
    bool loadOk = false;     // false: ファイルを読めなかった
    bool validUtf8 = false;  // false: UTF-8として解釈できない（保存・追加を禁止）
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
// 編集中（未保存）の内容をパスごとに保持し、検索・選択変更で消えないようにする。
static std::map<std::wstring, std::wstring> g_unsavedEdits;
static std::wstring g_currentPath;  // エディタに表示中のエイリアスのパス
static bool g_currentEditable = false;
static bool g_suppressEditorChange = false;  // SetWindowTextW由来のEN_CHANGEを無視する
static bool g_refreshingList = false;        // 一覧再構築中のLVN_ITEMCHANGEDを無視する
// 変換失敗（非UTF-8等）を空文字列と区別できる版。失敗時はfalseを返す。
static bool try_utf8_to_wide(const std::string& value, std::wstring& result) {
    result.clear();
    if (value.empty()) return true;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (n <= 0) return false;
    result.assign(static_cast<size_t>(n), L'\0');
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), n) == n;
}

static bool try_wide_to_utf8(const std::wstring& value, std::string& result) {
    result.clear();
    if (value.empty()) return true;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    result.assign(static_cast<size_t>(n), '\0');
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), n, nullptr, nullptr) == n;
}

static std::wstring to_lower(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), towlower);
    return value;
}

static std::wstring editor_text() {
    int length = GetWindowTextLengthW(g_editor);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    GetWindowTextW(g_editor, text.data(), length + 1);
    text.resize(static_cast<size_t>(length));
    return text;
}

static void set_editor_text(const std::wstring& text) {
    g_suppressEditorChange = true;
    SetWindowTextW(g_editor, text.c_str());
    g_suppressEditorChange = false;
}

// 空ファイル（成功・0バイト）と読み込み失敗を区別する。
static bool read_file(const fs::path& path, std::string& data) {
    data.clear();
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    data.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return !stream.bad();
}

// 同じフォルダ内の一時ファイルへ書いてから置き換える。失敗しても元ファイルは残る。
static bool save_file_atomically(const fs::path& path, const std::string& data) {
    fs::path tmp = path;
    tmp += L".tmp-" + std::to_wstring(GetCurrentProcessId());
    {
        std::ofstream stream(tmp, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        if (!data.empty()) stream.write(data.data(), static_cast<std::streamsize>(data.size()));
        stream.flush();
        if (!stream.good()) {
            stream.close();
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
        stream.close();
        if (stream.fail()) {
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        fs::remove(tmp, ec);
        return false;
    }
    return true;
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
            auto ext = to_lower(it->path().extension().wstring());
            if (ext != L".object" && ext != L".effect") continue;
            // ルート同士が重なっても同じファイルを二重に載せない。
            const std::wstring key = to_lower(it->path().wstring());
            bool duplicate = false;
            for (const auto& existing : g_entries) {
                if (to_lower(existing.path.wstring()) == key) { duplicate = true; break; }
            }
            if (duplicate) continue;
            AliasEntry entry;
            entry.path = it->path();
            entry.name = it->path().stem().wstring();
            entry.extension = ext;
            entry.loadOk = read_file(it->path(), entry.data);
            std::wstring decoded;
            entry.validUtf8 = entry.loadOk && try_utf8_to_wide(entry.data, decoded);
            g_entries.push_back(std::move(entry));
        }
    }
    // 同名でも拡張子・所在パスで並びが安定するようにする。
    std::sort(g_entries.begin(), g_entries.end(), [](const AliasEntry& a, const AliasEntry& b) {
        if (a.name != b.name) return a.name < b.name;
        if (a.extension != b.extension) return a.extension < b.extension;
        return a.path.wstring() < b.path.wstring();
    });
}

static void update_selection() {
    if (g_refreshingList) return;
    g_selectedData.clear();
    int selected = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (selected < 0 || static_cast<size_t>(selected) >= g_visible.size()) {
        g_currentPath.clear();
        g_currentEditable = false;
        EnableWindow(g_insert, FALSE);
        EnableWindow(g_save, FALSE);
        EnableWindow(g_duplicate, FALSE);
        EnableWindow(g_rename, FALSE);
        SendMessageW(g_editor, EM_SETREADONLY, TRUE, 0);
        set_editor_text(L"");
        return;
    }
    const auto& entry = g_entries[g_visible[selected]];
    g_currentPath = entry.path.wstring();
    g_currentEditable = entry.loadOk && entry.validUtf8;
    g_selectedData = entry.data;
    if (!entry.loadOk) {
        set_editor_text(L"（このファイルは読み込めませんでした。元の内容を守るため、保存とタイムラインへの追加はできません）");
    } else if (!entry.validUtf8) {
        set_editor_text(L"（このファイルはUTF-8として読み込めませんでした。元の内容を守るため、保存とタイムラインへの追加はできません）");
    } else {
        auto unsaved = g_unsavedEdits.find(g_currentPath);
        if (unsaved != g_unsavedEdits.end()) {
            set_editor_text(unsaved->second);
        } else {
            std::wstring text;
            try_utf8_to_wide(entry.data, text);
            set_editor_text(text);
        }
    }
    SendMessageW(g_editor, EM_SETREADONLY, g_currentEditable ? FALSE : TRUE, 0);
    EnableWindow(g_insert, g_currentEditable && entry.extension == L".object");
    EnableWindow(g_save, g_currentEditable);
    EnableWindow(g_duplicate, TRUE);
    EnableWindow(g_rename, TRUE);
}

// キャッシュ済みの一覧に検索条件を適用するだけ（ファイルは読み直さない）。
static void apply_filter() {
    const std::wstring previousPath = g_currentPath;
    wchar_t query[512]{};
    GetWindowTextW(g_search, query, 512);
    const std::wstring filter = to_lower(std::wstring(query));
    g_refreshingList = true;
    g_visible.clear();
    ListView_DeleteAllItems(g_list);
    int selectRow = -1;
    for (size_t i = 0; i < g_entries.size(); ++i) {
        const auto& entry = g_entries[i];
        if (!filter.empty()) {
            const std::wstring haystack = to_lower(entry.name + entry.extension + L" " + entry.path.wstring());
            if (haystack.find(filter) == std::wstring::npos) continue;
        }
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(g_visible.size());
        std::wstring name = entry.name;
        item.pszText = name.data();
        ListView_InsertItem(g_list, &item);
        // 同名エイリアスを区別できるよう拡張子と所在フォルダも表示する。
        std::wstring extension = entry.extension;
        ListView_SetItemText(g_list, item.iItem, 1, extension.data());
        std::wstring folder = entry.path.parent_path().wstring();
        if (!entry.loadOk) folder += L"（読み込み失敗）";
        else if (!entry.validUtf8) folder += L"（非UTF-8）";
        ListView_SetItemText(g_list, item.iItem, 2, folder.data());
        if (entry.path.wstring() == previousPath) selectRow = item.iItem;
        g_visible.push_back(i);
    }
    if (selectRow < 0 && !g_visible.empty()) selectRow = 0;
    if (selectRow >= 0) ListView_SetItemState(g_list, selectRow, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    g_refreshingList = false;
    update_selection();
}

// reloadFiles=true のときだけ全ファイルを読み直す（起動時・再読み込み・複製/名前変更後）。
static void refresh_list(bool reloadFiles = true) {
    if (reloadFiles) collect_aliases();
    apply_filter();
}

static void insert_selected() {
    if (!g_edit || !g_editor || !g_currentEditable) return;
    if (!try_wide_to_utf8(editor_text(), g_selectedData)) {
        MessageBoxW(g_window, L"編集内容をUTF-8へ変換できませんでした。", L"Alias Manager", MB_ICONERROR);
        return;
    }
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
    if (fs::path(target) == entry.path) return;
    std::error_code ec;
    fs::copy_file(entry.path, fs::path(target), fs::copy_options::overwrite_existing, ec);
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
    const std::wstring oldPath = entry.path.wstring();
    if (!MoveFileExW(entry.path.c_str(), target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        MessageBoxW(g_window, L"エイリアス名を変更できませんでした。", L"Alias Manager", MB_ICONERROR);
        return;
    }
    auto unsaved = g_unsavedEdits.find(oldPath);
    if (unsaved != g_unsavedEdits.end()) {
        g_unsavedEdits[targetPath.wstring()] = std::move(unsaved->second);
        g_unsavedEdits.erase(unsaved);
    }
    if (g_currentPath == oldPath) g_currentPath = targetPath.wstring();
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
        col.cx = 150;
        ListView_InsertColumn(g_list, 0, &col);
        col.pszText = const_cast<LPWSTR>(L"種別");
        col.cx = 64;
        ListView_InsertColumn(g_list, 1, &col);
        col.pszText = const_cast<LPWSTR>(L"場所");
        col.cx = 130;
        ListView_InsertColumn(g_list, 2, &col);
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
        if (g_list) {
            const int listWidth = std::max(120, leftWidth - 16);
            ListView_SetColumnWidth(g_list, 0, listWidth * 42 / 100);
            ListView_SetColumnWidth(g_list, 1, 64);
            ListView_SetColumnWidth(g_list, 2, std::max(40, listWidth - listWidth * 42 / 100 - 64));
        }
        MoveWindow(g_editor, leftWidth + 8, 42, width - leftWidth - 16, height - 92, TRUE);
        MoveWindow(g_insert, leftWidth + 8, height - 42, 180, 30, TRUE);
        MoveWindow(g_save, leftWidth + 196, height - 42, 180, 30, TRUE);
        MoveWindow(g_duplicate, 8, height - 42, 80, 30, TRUE);
        MoveWindow(g_rename, 96, height - 42, 80, 30, TRUE);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wparam) == kSearchId && HIWORD(wparam) == EN_CHANGE) {
            // 検索のたびに全ファイルを読み直さない。キャッシュへ絞り込みだけ適用する。
            apply_filter();
            return 0;
        }
        if (LOWORD(wparam) == kEditorId && HIWORD(wparam) == EN_CHANGE) {
            if (!g_suppressEditorChange && g_currentEditable && !g_currentPath.empty()) {
                g_unsavedEdits[g_currentPath] = editor_text();
            }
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
            const int index = selected_entry_index();
            if (index >= 0) {
                auto& entry = g_entries[static_cast<size_t>(index)];
                if (!entry.loadOk || !entry.validUtf8) {
                    MessageBoxW(g_window, L"読み込めなかったファイルは、元の内容を守るため保存できません。", L"Alias Manager", MB_ICONWARNING);
                    return 0;
                }
                const std::wstring text = editor_text();
                if (text.empty() && MessageBoxW(g_window, L"空の内容で保存しますか？", L"Alias Manager", MB_ICONQUESTION | MB_YESNO) != IDYES) {
                    return 0;
                }
                std::string data;
                if (!try_wide_to_utf8(text, data)) {
                    MessageBoxW(g_window, L"編集内容をUTF-8へ変換できませんでした。保存は行われていません。", L"Alias Manager", MB_ICONERROR);
                    return 0;
                }
                if (!save_file_atomically(entry.path, data)) {
                    MessageBoxW(g_window, L"エイリアスを保存できませんでした。元のファイルは変更されていません。", L"Alias Manager", MB_ICONERROR);
                    return 0;
                }
                entry.data = data;
                g_selectedData = std::move(data);
                g_unsavedEdits.erase(entry.path.wstring());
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

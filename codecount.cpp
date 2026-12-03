// CodeCount: Windows GUI source-code statistics (C, C++, Java, Python, C#).
// Build with MinGW-w64: g++ codecount.cpp -std=gnu++17 -mthreads -municode -mwindows -lcomctl32 -lshell32 -lole32 -o CodeCount.exe

#define NOMINMAX
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <cwctype>
#include <commctrl.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

enum class Lang { C, Cpp, Java, Python, CSharp, Unknown };
constexpr int LanguageCount = 5;
constexpr int IdChoose = 1001;
constexpr int IdStart = 1006;
constexpr int IdExport = 1002;
constexpr int IdTable = 1003;
constexpr int IdCancel = 1004;
constexpr int IdProgress = 1005;
constexpr UINT WmScanProgress = WM_APP + 1;
constexpr UINT WmScanComplete = WM_APP + 2;

struct LineCount { long blank = 0, comment = 0, code = 0, functions = 0; };
struct Counter {
    long files = 0, blank = 0, comment = 0, code = 0, functions = 0;
    std::vector<long> perFileCode;
};
struct Summary {
    long maximum = 0, minimum = 0;
    double mean = 0, median = 0;
};

HWND g_window = nullptr, g_table = nullptr, g_pathLabel = nullptr, g_status = nullptr, g_progress = nullptr;
HWND g_chooseButton = nullptr, g_cancelButton = nullptr, g_exportButton = nullptr;
HFONT g_font = nullptr, g_boldFont = nullptr;
std::wstring g_root;
std::array<Counter, LanguageCount> g_counts{};
std::atomic<bool> g_cancelScan{false};
std::atomic<long> g_scannedFiles{0};
std::thread g_scanThread;
bool g_scanSucceeded = false;
std::wstring g_scanError;
std::wstring g_requestedRoot;
bool g_closeAfterScan = false;
HWND g_startButton = nullptr;
HFONT g_titleFont = nullptr, g_metricFont = nullptr;
HBRUSH g_whiteBrush = nullptr;
const COLORREF Navy = RGB(24, 46, 73), Teal = RGB(25, 143, 137);
const COLORREF Background = RGB(244, 247, 251), Ink = RGB(30, 52, 76);
void layoutDashboard(HWND window);
void paintDashboard(HWND window, HDC dc);


std::wstring lower(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) { return (wchar_t)towlower(ch); });
    return value;
}

Lang detectLang(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    const std::wstring ext = (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) ? lower(path.substr(dot)) : L"";
    if (ext == L".c" || ext == L".i") return Lang::C;
    if (ext == L".cpp" || ext == L".cc" || ext == L".cxx" || ext == L".h" || ext == L".hpp" || ext == L".hh" || ext == L".hxx") return Lang::Cpp;
    if (ext == L".java") return Lang::Java;
    if (ext == L".py" || ext == L".pyw") return Lang::Python;
    if (ext == L".cs") return Lang::CSharp;
    return Lang::Unknown;
}

bool readTextFile(const std::wstring& path, std::string& out) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 256LL * 1024 * 1024) { CloseHandle(file); return false; }
    std::string bytes((size_t)size.QuadPart, '\0');
    DWORD read = 0;
    const bool readOk = bytes.empty() || (ReadFile(file, &bytes[0], (DWORD)bytes.size(), &read, nullptr) && read == bytes.size());
    CloseHandle(file);
    if (!readOk) return false;
    if (bytes.size() >= 2) {
        const auto b0 = (unsigned char)bytes[0], b1 = (unsigned char)bytes[1];
        const bool le = b0 == 0xFF && b1 == 0xFE, be = b0 == 0xFE && b1 == 0xFF;
        if (le || be) {
            out.clear(); out.reserve(bytes.size() / 2);
            for (size_t i = 2; i + 1 < bytes.size(); i += 2) {
                unsigned a = (unsigned char)bytes[i], b = (unsigned char)bytes[i + 1];
                unsigned cp = le ? a | (b << 8) : (a << 8) | b;
                if (cp == '\r' || cp == '\n') out += (char)cp;
                else if (cp < 128) out += (char)cp;
                else out += '?';
            }
            return true;
        }
    }
    size_t start = 0;
    if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF) start = 3;
    for (size_t i = start; i < bytes.size(); ++i) if (bytes[i] == '\0') return false;
    out.assign(bytes.begin() + start, bytes.end());
    return true;
}

std::string trim(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) return {};
    const size_t last = s.find_last_not_of(" \t\r\n\f\v");
    return s.substr(first, last - first + 1);
}

bool isFunctionLine(const std::string& line, Lang lang) {
    const std::string t = trim(line);
    if (t.empty()) return false;
    if (lang == Lang::Python) return t.rfind("def ", 0) == 0 || t.rfind("async def ", 0) == 0;
    if (t[0] == '#' || t.rfind("//", 0) == 0 || t.rfind("/*", 0) == 0 || t.rfind("*", 0) == 0) return false;
    if (t.find('(') == std::string::npos || t.find(')') == std::string::npos) return false;
    // A return type/modifier before the method name helps distinguish declarations from call sites.
    const size_t open = t.find('(');
    const std::string prefix = trim(t.substr(0, open));
    if (prefix.empty()) return false;
    const size_t split = prefix.find_last_of(" \t*&:>");
    const std::string name = prefix.substr(split == std::string::npos ? 0 : split + 1);
    if (split == std::string::npos && prefix.find("::") == std::string::npos) return false;
    if (split != std::string::npos) {
        const std::string returnType = trim(prefix.substr(0, split));
        if (returnType.empty()) return false;
        const char last = returnType.back();
        if (!std::isalnum((unsigned char)last) && last != '_' && last != '>') return false;
    }
    static const char* control[] = {"if", "for", "while", "switch", "catch", "foreach", "using", "return", "new", "throw", "nameof", "typeof", "sizeof"};
    for (const char* word : control) if (name == word) return false;
    return t.find('{') != std::string::npos || t.back() == ';' || t.find("=>") != std::string::npos;
}

LineCount countLines(const std::string& text, Lang lang) {
    const bool cFamily = lang != Lang::Python;
    bool inBlock = false;
    char quote = 0;
    bool escaped = false;
    int pythonTripleQuote = 0;
    LineCount result;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        bool hasCode = false, hasComment = false;
        std::string code;
        for (size_t i = 0; i < line.size();) {
            if (pythonTripleQuote){
                hasCode = true;
                const std::string marker = pythonTripleQuote == 1 ? "'''" : "\"\"\"";
                if (line.compare(i, 3, marker) == 0) { i += 3; pythonTripleQuote = 0; }
                else { code += ' '; ++i; }
                continue;
            }
            if (quote) {
                if (!std::isspace((unsigned char)line[i])) code += ' ';
                if (escaped) escaped = false;
                else if (line[i] == '\\') escaped = true;
                else if (line[i] == quote) quote = 0;
                ++i;
                continue;
            }
            if (inBlock) {
                hasComment = true;
                if (i + 1 < line.size() && line[i] == '*' && line[i + 1] == '/') { inBlock = false; i += 2; }
                else ++i;
                continue;
            }
            if (i + 1 < line.size() && line[i] == '/' && line[i + 1] == '*') {
                hasComment = true; inBlock = true; i += 2; continue;
            }
            if (cFamily && i + 1 < line.size() && line[i] == '/' && line[i + 1] == '/') {
                hasComment = true; break;
            }
            if (!cFamily && line[i] == '#') { hasComment = true; break; }
            if (!cFamily && i + 2 < line.size() && (line.compare(i, 3, "'''") == 0 || line.compare(i, 3, "\"\"\"") == 0)) {
                hasCode = true; pythonTripleQuote = line[i] == '\'' ? 1 : 2; code += "   "; i += 3; continue;
            }
            if (line[i] == '\'' || line[i] == '"') { quote = line[i++]; escaped = false; hasCode = true; code += ' '; continue; }
            if (!std::isspace((unsigned char)line[i])) { hasCode = true; code += line[i]; }
            else code += line[i];
            ++i;
        }
        if (hasCode) {
            ++result.code;
            if (isFunctionLine(code, lang)) ++result.functions;
        } else if (hasComment || inBlock || pythonTripleQuote) ++result.comment;
        else ++result.blank;
        // Ordinary quotes do not span lines in these languages unless explicitly continued.
        if (quote && (line.empty() || line.back() != '\\')) { quote = 0; escaped = false; }
    }
    return result;
}

const wchar_t* langName(int i) {
    static const wchar_t* names[] = {L"C", L"C++", L"JAVA", L"Python", L"C#"};
    return names[i];
}

Summary summarize(const Counter& c) {
    Summary s;
    if (c.perFileCode.empty()) return s;
    auto values = c.perFileCode;
    std::sort(values.begin(), values.end());
    s.minimum = values.front(); s.maximum = values.back();
    s.mean = (double)std::accumulate(values.begin(), values.end(), 0LL) / values.size();
    const size_t mid = values.size() / 2;
    s.median = values.size() % 2 ? values[mid] : (values[mid - 1] + values[mid]) / 2.0;
    return s;
}

Counter totalCounter() {
    Counter total;
    for (const Counter& c : g_counts) {
        total.files += c.files; total.blank += c.blank; total.comment += c.comment;
        total.code += c.code; total.functions += c.functions;
        total.perFileCode.insert(total.perFileCode.end(), c.perFileCode.begin(), c.perFileCode.end());
    }
    return total;
}

bool isExcludedDirectory(const std::wstring& name) {
    const std::wstring value = lower(name);
    if (!value.empty() && value[0] == L'.') return true;
    static const wchar_t* excluded[] = {L"build", L"bin", L"obj", L"dist", L"node_modules", L".vs", L".idea", L"packages"};
    return std::find(std::begin(excluded), std::end(excluded), value) != std::end(excluded);
}

bool scanEntry(const std::wstring& path, std::array<Counter, LanguageCount>& counts) {
    if (g_cancelScan.load()) return true;
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW((path + L"\\*").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) return false;
    do {
        if (g_cancelScan.load()) break;
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L"..") continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || isExcludedDirectory(name)) continue;
            scanEntry(path + L"\\" + name, counts);
            continue;
        }
        const std::wstring fullPath = path + L"\\" + name;
        const Lang lang = detectLang(fullPath);
        if (lang == Lang::Unknown) continue;
        const long scanned = ++g_scannedFiles;
        if (scanned == 1 || scanned % 100 == 0) PostMessageW(g_window, WmScanProgress, (WPARAM)scanned, 0);
        std::string text;
        if (!readTextFile(fullPath, text)) continue;
        const LineCount lines = countLines(text, lang);
        Counter& c = counts[(int)lang];
        ++c.files; c.blank += lines.blank; c.comment += lines.comment; c.code += lines.code; c.functions += lines.functions;
        c.perFileCode.push_back(lines.code);
    } while (FindNextFileW(search, &data));
    FindClose(search);
    return true;
}

bool scanDirectory(const std::wstring& root, std::array<Counter, LanguageCount>& counts, std::wstring& error) {
    counts = {};
    const DWORD attributes = GetFileAttributesW(root.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        error = L"所选路径不是有效目录，或当前无法访问。";
        return false;
    }
    if (scanEntry(root, counts)) return true;
    error = L"无法读取所选目录，请确认目录存在且可访问。";
    return false;
}

std::wstring number(long value) { return std::to_wstring(value); }
std::wstring decimal(double value) {
    std::wostringstream out; out << std::fixed << std::setprecision(1) << value; return out.str();
}

void setCell(int row, int column, const std::wstring& value) {
    LVITEMW item{}; item.iSubItem = column; item.pszText = const_cast<wchar_t*>(value.c_str());
    if (column == 0) { item.mask = LVIF_TEXT; item.iItem = row; ListView_InsertItem(g_table, &item); }
    else ListView_SetItemText(g_table, row, column, const_cast<wchar_t*>(value.c_str()));
}

void refreshTable() {
    ListView_DeleteAllItems(g_table);
    InvalidateRect(g_window, nullptr, FALSE);
    for (int row = 0; row <= LanguageCount; ++row) {
        const Counter c = row == LanguageCount ? totalCounter() : g_counts[row];
        const Summary s = summarize(c);
        const std::wstring empty = c.files ? L"" : L"—";
        setCell(row, 0, row == LanguageCount ? L"总计" : langName(row)); setCell(row, 1, number(c.files)); setCell(row, 2, number(c.code));
        setCell(row, 3, number(c.blank)); setCell(row, 4, number(c.comment)); setCell(row, 5, number(c.functions));
        setCell(row, 6, c.files ? number(s.maximum) : empty); setCell(row, 7, c.files ? number(s.minimum) : empty);
        setCell(row, 8, c.files ? decimal(s.mean) : empty); setCell(row, 9, c.files ? decimal(s.median) : empty);
    }
}

std::wstring chooseFolder(HWND owner) {
    BROWSEINFOW info{}; wchar_t display[MAX_PATH] = {};
    info.hwndOwner = owner; info.pszDisplayName = display;
    info.lpszTitle = L"请选择需要统计的项目目录";
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    PIDLIST_ABSOLUTE list = SHBrowseForFolderW(&info);
    if (!list) return {};
    wchar_t path[MAX_PATH] = {};
    const bool ok = SHGetPathFromIDListW(list, path) != FALSE;
    CoTaskMemFree(list);
    return ok ? path : L"";
}

void exportResult(HWND owner) {
    std::ofstream file("result.txt", std::ios::binary);
    if (!file) { MessageBoxW(owner, L"无法在程序当前目录创建 result.txt。", L"导出失败", MB_ICONERROR); return; }
    std::wostringstream output;
    output << L"统计目录：" << g_root << L"\n\n";
    output << L"语言\t源文件数\t代码行数\t空行数\t注释行数\t函数个数\t最大值\t最小值\t均值\t中位数\n";
    for (int i = 0; i < LanguageCount; ++i) {
        const Counter& c = g_counts[i]; const Summary s = summarize(c);
        output << langName(i) << L'\t' << c.files << L'\t' << c.code << L'\t' << c.blank << L'\t' << c.comment << L'\t' << c.functions << L'\t';
        if (c.files) output << s.maximum << L'\t' << s.minimum << L'\t' << decimal(s.mean) << L'\t' << decimal(s.median);
        else output << L"—\t—\t—\t—";
        output << L'\n';
    }
    const Counter total = totalCounter(); const Summary totalSummary = summarize(total);
    output << L"总计\t" << total.files << L'\t' << total.code << L'\t' << total.blank << L'\t' << total.comment << L'\t' << total.functions << L'\t';
    if (total.files) output << totalSummary.maximum << L'\t' << totalSummary.minimum << L'\t' << decimal(totalSummary.mean) << L'\t' << decimal(totalSummary.median);
    else output << L"—\t—\t—\t—";
    output << L'\n';
    const std::wstring contents = output.str();
    const int bytesNeeded = WideCharToMultiByte(CP_UTF8, 0, contents.data(), (int)contents.size(), nullptr, 0, nullptr, nullptr);
    std::string utf8((size_t)bytesNeeded, '\0');
    if (bytesNeeded > 0) WideCharToMultiByte(CP_UTF8, 0, contents.data(), (int)contents.size(), &utf8[0], bytesNeeded, nullptr, nullptr);
    file.write("\xEF\xBB\xBF", 3);
    file.write(utf8.data(), (std::streamsize)utf8.size());
    if (!file) { MessageBoxW(owner, L"写入 result.txt 时发生错误。", L"导出失败", MB_ICONERROR); return; }
    MessageBoxW(owner, L"统计结果已保存到程序当前目录的 result.txt。", L"导出完成", MB_ICONINFORMATION);
}

void startScan(const std::wstring& root) {
    if (g_scanThread.joinable()) g_scanThread.join();
    g_cancelScan = false; g_scannedFiles = 0; g_scanSucceeded = false; g_scanError.clear();
    SetWindowTextW(g_pathLabel, root.c_str());
    g_requestedRoot = root;
    SetWindowTextW(g_status, L"正在扫描…");
    EnableWindow(g_chooseButton, FALSE); EnableWindow(g_startButton, FALSE); EnableWindow(g_pathLabel, FALSE); EnableWindow(g_exportButton, FALSE); EnableWindow(g_cancelButton, TRUE);
    ShowWindow(g_progress,SW_SHOW);
    SendMessageW(g_progress, PBM_SETMARQUEE, TRUE, 25);
    g_scanThread = std::thread([root]() {
        std::array<Counter, LanguageCount> results{};
        std::wstring error;
        const bool success = scanDirectory(root, results, error);
        if (success && !g_cancelScan.load()) g_counts = std::move(results);
        g_scanSucceeded = success && !g_cancelScan.load();
        g_scanError = std::move(error);
        PostMessageW(g_window, WmScanComplete, 0, 0);
    });
}

void createTable(HWND window) {
    g_table = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                              18, 120, 904, 250, window, (HMENU)IdTable, GetModuleHandleW(nullptr), nullptr);
    ListView_SetExtendedListViewStyle(g_table, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
    const wchar_t* headers[] = {L"语言", L"源文件数", L"代码行数", L"空行数", L"注释行数", L"函数个数", L"最大值", L"最小值", L"均值", L"中位数"};
    const int widths[] = {90, 90, 90, 90, 90, 90, 90, 90, 90, 90};
    for (int i = 0; i < 10; ++i) {
        LVCOLUMNW col{}; col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT; col.pszText = const_cast<wchar_t*>(headers[i]);
        col.cx = widths[i]; col.fmt = LVCFMT_CENTER; ListView_InsertColumn(g_table, i, &col);
    }
    ListView_SetBkColor(g_table, RGB(255, 255, 255));
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE: {
            g_whiteBrush = CreateSolidBrush(RGB(255,255,255));
            g_font = CreateFontW(-16,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
            g_boldFont = CreateFontW(-18,0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
            g_titleFont = CreateFontW(-28,0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
            g_metricFont = CreateFontW(-29,0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
            g_pathLabel = CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|ES_AUTOHSCROLL,0,0,0,0,window,nullptr,nullptr,nullptr);
            SendMessageW(g_pathLabel, EM_SETCUEBANNER, FALSE, (LPARAM)L"输入或浏览需要统计的项目目录");
            auto button = [window](const wchar_t* text,int id) {
                return CreateWindowW(L"BUTTON",text,WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_OWNERDRAW,0,0,0,0,window,(HMENU)(INT_PTR)id,nullptr,nullptr);
            };
            g_chooseButton=button(L"浏览…",IdChoose);
            g_startButton=button(L"开始统计",IdStart);
            g_cancelButton=button(L"取消",IdCancel);
            g_exportButton=button(L"导出结果",IdExport);
            g_status=CreateWindowW(L"STATIC",L"请选择项目目录，然后点击开始统计。",WS_CHILD|WS_VISIBLE|SS_PATHELLIPSIS,0,0,0,0,window,nullptr,nullptr,nullptr);
            g_progress=CreateWindowExW(0,PROGRESS_CLASSW,L"",WS_CHILD|PBS_MARQUEE,0,0,0,0,window,(HMENU)IdProgress,nullptr,nullptr);
            createTable(window);
            for(HWND c : {g_pathLabel,g_chooseButton,g_startButton,g_cancelButton,g_exportButton,g_status,g_table}) SendMessageW(c,WM_SETFONT,(WPARAM)g_font,TRUE);
            ListView_SetTextColor(g_table,Ink);
            ListView_SetOutlineColor(g_table,RGB(227,233,241));
            EnableWindow(g_cancelButton,FALSE); EnableWindow(g_exportButton,FALSE);
            refreshTable(); layoutDashboard(window);
            return 0;
        }
        case WM_SIZE: layoutDashboard(window); InvalidateRect(window,nullptr,FALSE); return 0;
        case WM_GETMINMAXINFO: {
            auto m=(MINMAXINFO*)lParam; m->ptMinTrackSize={960,720}; return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps; HDC dc=BeginPaint(window,&ps);
            RECT r; GetClientRect(window,&r);
            HDC buffer=CreateCompatibleDC(dc); HBITMAP bmp=CreateCompatibleBitmap(dc,r.right,r.bottom);
            auto old=SelectObject(buffer,bmp); paintDashboard(window,buffer);
            BitBlt(dc,0,0,r.right,r.bottom,buffer,0,0,SRCCOPY);
            SelectObject(buffer,old); DeleteObject(bmp); DeleteDC(buffer); EndPaint(window,&ps); return 0;
        }
        case WM_CTLCOLORSTATIC:
            SetTextColor((HDC)wParam,RGB(101,119,139)); SetBkColor((HDC)wParam,RGB(255,255,255)); return (LRESULT)g_whiteBrush;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)wParam,Ink); SetBkColor((HDC)wParam,RGB(255,255,255)); return (LRESULT)g_whiteBrush;
        case WM_DRAWITEM: {
            auto d=(DRAWITEMSTRUCT*)lParam; if(d->CtlType!=ODT_BUTTON) break;
            bool enabled=!(d->itemState&ODS_DISABLED), primary=d->CtlID==IdStart;
            COLORREF bg=!enabled?RGB(226,231,238):(primary?Teal:RGB(239,244,249));
            if(enabled && (d->itemState&ODS_SELECTED)) bg=primary?RGB(18,115,111):RGB(220,230,240);
            HBRUSH b=CreateSolidBrush(bg); HPEN pen=CreatePen(PS_SOLID,1,bg);
            auto ob=SelectObject(d->hDC,b); auto op=SelectObject(d->hDC,pen);
            RoundRect(d->hDC,d->rcItem.left,d->rcItem.top,d->rcItem.right,d->rcItem.bottom,6,6);
            SelectObject(d->hDC,ob); SelectObject(d->hDC,op); DeleteObject(b); DeleteObject(pen);
            wchar_t text[80]; GetWindowTextW(d->hwndItem,text,80);
            SetBkMode(d->hDC,TRANSPARENT); SetTextColor(d->hDC,!enabled?RGB(147,158,174):(primary?RGB(255,255,255):Ink));
            auto font=SelectObject(d->hDC,g_font); DrawTextW(d->hDC,text,-1,&d->rcItem,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
            SelectObject(d->hDC,font);
            if(d->itemState&ODS_FOCUS) {RECT focus=d->rcItem; InflateRect(&focus,-4,-4); DrawFocusRect(d->hDC,&focus);} return TRUE;
        }
        case WM_NOTIFY: {
            auto hdr=(NMHDR*)lParam;
            if(hdr->hwndFrom==g_table && hdr->code==NM_CUSTOMDRAW) {
                auto cd=(NMLVCUSTOMDRAW*)lParam;
                if(cd->nmcd.dwDrawStage==CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if(cd->nmcd.dwDrawStage==CDDS_ITEMPREPAINT) {
                    int row=(int)cd->nmcd.dwItemSpec;
                    cd->clrText=Ink; cd->clrTextBk=row==LanguageCount?RGB(228,244,241):(row%2?RGB(247,250,253):RGB(255,255,255));
                    return CDRF_DODEFAULT;
                }
            } break;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == IdChoose) {
                const std::wstring selected = chooseFolder(window);
                if (!selected.empty()) SetWindowTextW(g_pathLabel, selected.c_str());
                return 0;
            }
            if (LOWORD(wParam) == IdStart) {
                int length=GetWindowTextLengthW(g_pathLabel);
                std::wstring path((size_t)length+1,L'\0'); GetWindowTextW(g_pathLabel,&path[0],length+1); path.resize(length);
                size_t a=path.find_first_not_of(L" \t\r\n");
                if(a==std::wstring::npos) {MessageBoxW(window,L"请先输入或选择项目目录。",L"选择目录",MB_ICONINFORMATION); return 0;}
                path=path.substr(a,path.find_last_not_of(L" \t\r\n")-a+1);
                if(path.size()>1 && path.front()==L'"' && path.back()==L'"') path=path.substr(1,path.size()-2);
                startScan(path); return 0;
            }
            if (LOWORD(wParam) == IdCancel) {
                g_cancelScan = true;
                EnableWindow(g_cancelButton, FALSE);
                SetWindowTextW(g_status, L"正在取消扫描…");
                return 0;
            }
            if (LOWORD(wParam) == IdExport) { exportResult(window); return 0; }
            break;
        case WmScanProgress:
            SetWindowTextW(g_status, (L"正在扫描…已检查 " + std::to_wstring((long)wParam) + L" 个源文件").c_str());
            return 0;
        case WmScanComplete:
            if (g_scanThread.joinable()) g_scanThread.join();
            SendMessageW(g_progress, PBM_SETMARQUEE, FALSE, 0);
            ShowWindow(g_progress,SW_HIDE);
            EnableWindow(g_chooseButton, TRUE); EnableWindow(g_startButton, TRUE); EnableWindow(g_pathLabel, TRUE); EnableWindow(g_exportButton, !g_root.empty() || g_scanSucceeded); EnableWindow(g_cancelButton, FALSE);
            if (g_scanSucceeded) {
                g_root = g_requestedRoot;
                SetWindowTextW(g_pathLabel, g_root.c_str());
                refreshTable();
                const Counter total = totalCounter();
                SetWindowTextW(g_status, (L"完成：统计 " + std::to_wstring(total.files) + L" 个文件；函数数为估算值。" ).c_str());
            } else if (g_cancelScan.load()) {
                SetWindowTextW(g_status, L"扫描已取消，保留上一次完成的统计结果。");
                SetWindowTextW(g_pathLabel, g_requestedRoot.c_str());
            } else {
                SetWindowTextW(g_status, L"统计失败。");
                SetWindowTextW(g_pathLabel, g_requestedRoot.c_str());
                MessageBoxW(window, g_scanError.c_str(), L"统计失败", MB_ICONERROR);
            }
            if (g_closeAfterScan) DestroyWindow(window);
            return 0;
        case WM_CLOSE:
            if (g_scanThread.joinable()) {
                g_closeAfterScan = true; g_cancelScan = true;
                SetWindowTextW(g_status, L"正在停止扫描，完成后关闭窗口…");
                EnableWindow(g_chooseButton, FALSE); EnableWindow(g_startButton, FALSE); EnableWindow(g_pathLabel, FALSE); EnableWindow(g_exportButton, FALSE); EnableWindow(g_cancelButton, FALSE);
                return 0;
            }
            DestroyWindow(window); return 0;
        case WM_DESTROY:
            g_cancelScan = true;
            if (g_scanThread.joinable()) g_scanThread.join();
            if (g_font) DeleteObject(g_font); if (g_boldFont) DeleteObject(g_boldFont);
            DeleteObject(g_titleFont); DeleteObject(g_metricFont); DeleteObject(g_whiteBrush);
            PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void layoutDashboard(HWND window) {
    if(!g_table) return;
    RECT r; GetClientRect(window,&r); int w=r.right,h=r.bottom;
    MoveWindow(g_pathLabel,42,183,w-434,42,TRUE);
    MoveWindow(g_chooseButton,w-380,183,100,42,TRUE);
    MoveWindow(g_startButton,w-268,183,126,42,TRUE);
    MoveWindow(g_cancelButton,w-130,183,88,42,TRUE);
    MoveWindow(g_table,40,448,w-80,h-548,TRUE);
    MoveWindow(g_status,44,h-66,w-270,25,TRUE);
    MoveWindow(g_exportButton,w-190,h-76,146,40,TRUE);
    MoveWindow(g_progress,44,h-35,w-270,5,TRUE);
    int width=(w-84)/10;
    for(int i=0;i<10;++i) ListView_SetColumnWidth(g_table,i,width);
}

void paintDashboard(HWND window,HDC dc) {
    RECT r; GetClientRect(window,&r); int w=r.right,h=r.bottom;
    auto fill=[&](RECT box,COLORREF color){HBRUSH b=CreateSolidBrush(color);FillRect(dc,&box,b);DeleteObject(b);};
    auto text=[&](const wchar_t* value,RECT box,HFONT font,COLORREF color){auto f=SelectObject(dc,font);SetBkMode(dc,TRANSPARENT);SetTextColor(dc,color);DrawTextW(dc,value,-1,&box,DT_LEFT|DT_SINGLELINE|DT_VCENTER);SelectObject(dc,f);};
    auto card=[&](RECT box){HBRUSH b=CreateSolidBrush(RGB(255,255,255)); HPEN p=CreatePen(PS_SOLID,1,RGB(228,234,242));auto ob=SelectObject(dc,b);auto op=SelectObject(dc,p);RoundRect(dc,box.left,box.top,box.right,box.bottom,12,12);SelectObject(dc,ob);SelectObject(dc,op);DeleteObject(b);DeleteObject(p);};
    fill(r,Background); fill({0,0,w,116},Navy); fill({0,116,w,120},Teal);
    text(L"代码统计工作台",{30,18,w-30,60},g_titleFont,RGB(255,255,255));
    text(L"快速查看项目规模、语言分布与源文件行数概况",{32,64,w-30,94},g_font,RGB(175,202,226));
    card({24,138,w-24,264}); text(L"项目目录",{44,148,w-44,178},g_boldFont,Ink);
    Counter total=totalCounter();
    const wchar_t* labels[]={L"源文件数",L"代码行数",L"注释行数"};
    long values[]={total.files,total.code,total.comment};
    int span=(w-80)/3;
    for(int i=0;i<3;++i) {
        int x=24+i*(span+16); int right=i==2?w-24:x+span;
        card({x,284,right,382});
        text(labels[i],{x+20,296,right-12,324},g_font,RGB(104,122,143));
        auto value=number(values[i]); text(value.c_str(),{x+20,326,right-12,367},g_metricFont,Ink);
    }
    card({24,400,w-24,h-20}); text(L"统计明细",{44,410,w-44,440},g_boldFont,Ink);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    auto dpiAware = reinterpret_cast<BOOL (WINAPI*)()>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware"));
    if (dpiAware) dpiAware();
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS}; InitCommonControlsEx(&controls);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const wchar_t className[] = L"CodeCountWindow";
    WNDCLASSW wc{}; wc.lpfnWndProc = WindowProc; wc.hInstance = instance; wc.lpszClassName = className;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512)); RegisterClassW(&wc);
    g_window = CreateWindowExW(0, className, L"CodeCount · 代码统计", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, 1140, 850, nullptr, nullptr, instance, nullptr);
    if (!g_window) { CoUninitialize(); return 1; }
    ShowWindow(g_window, show); UpdateWindow(g_window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { if (!IsDialogMessageW(g_window,&message)) {TranslateMessage(&message); DispatchMessageW(&message);} }
    CoUninitialize(); return (int)message.wParam;
}

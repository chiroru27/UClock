#include "common/Config.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <vector>

namespace uclock {

namespace {

std::wstring Trim(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

// UTF-8（BOM有無）および UTF-16LE（BOM付）の両方に対応してテキストを読み込む
bool ReadTextFileAutoEncoding(const std::wstring& path, std::wstring& outText) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    std::vector<unsigned char> bytes(
        (std::istreambuf_iterator<char>(ifs)),
        std::istreambuf_iterator<char>());

    if (bytes.empty()) {
        outText.clear();
        return true;
    }

    // UTF-16 LE BOM (FF FE)
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        const size_t wcharCount = (bytes.size() - 2) / 2;
        outText.resize(wcharCount);
        if (wcharCount > 0) {
            std::memcpy(outText.data(), bytes.data() + 2, wcharCount * sizeof(wchar_t));
        }
        return true;
    }

    // UTF-8 BOM (EF BB BF) をスキップ
    size_t offset = 0;
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        offset = 3;
    }

    const char* utf8Ptr = reinterpret_cast<const char*>(bytes.data() + offset);
    const int utf8Len = static_cast<int>(bytes.size() - offset);
    if (utf8Len <= 0) {
        outText.clear();
        return true;
    }

    int wideLen = MultiByteToWideChar(CP_UTF8, 0, utf8Ptr, utf8Len, nullptr, 0);
    if (wideLen <= 0) {
        // UTF-8 として解釈できない場合はシステム既定コードページにフォールバック
        wideLen = MultiByteToWideChar(CP_ACP, 0, utf8Ptr, utf8Len, nullptr, 0);
        if (wideLen <= 0) return false;
        outText.resize(static_cast<size_t>(wideLen));
        MultiByteToWideChar(CP_ACP, 0, utf8Ptr, utf8Len, outText.data(), wideLen);
        return true;
    }

    outText.resize(static_cast<size_t>(wideLen));
    MultiByteToWideChar(CP_UTF8, 0, utf8Ptr, utf8Len, outText.data(), wideLen);
    return true;
}

using IniMap = std::map<std::wstring, std::map<std::wstring, std::wstring>>;

IniMap ParseIni(const std::wstring& content) {
    IniMap data;
    std::wistringstream iss(content);
    std::wstring line;
    std::wstring currentSection;

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        const std::wstring trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == L';' || trimmed[0] == L'#') {
            continue;
        }
        if (trimmed.front() == L'[' && trimmed.back() == L']') {
            currentSection = ToLower(Trim(trimmed.substr(1, trimmed.size() - 2)));
            continue;
        }
        const size_t eqPos = trimmed.find(L'=');
        if (eqPos == std::wstring::npos) {
            continue;
        }
        const std::wstring key = ToLower(Trim(trimmed.substr(0, eqPos)));
        const std::wstring val = Trim(trimmed.substr(eqPos + 1));
        if (!key.empty()) {
            data[currentSection][key] = val;
        }
    }
    return data;
}

std::wstring GetStr(const IniMap& ini, const wchar_t* section, const wchar_t* key, const std::wstring& def) {
    auto sit = ini.find(ToLower(section));
    if (sit == ini.end()) return def;
    auto kit = sit->second.find(ToLower(key));
    if (kit == sit->second.end()) return def;
    return kit->second;
}

double GetDouble(const IniMap& ini, const wchar_t* section, const wchar_t* key, double def) {
    const std::wstring s = GetStr(ini, section, key, L"");
    if (s.empty()) return def;
    try {
        return std::stod(s);
    } catch (...) {
        return def;
    }
}

int GetInt(const IniMap& ini, const wchar_t* section, const wchar_t* key, int def) {
    const std::wstring s = GetStr(ini, section, key, L"");
    if (s.empty()) return def;
    try {
        return std::stoi(s);
    } catch (...) {
        return def;
    }
}

// UTF-16 -> UTF-8 変換
std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int sizeNeeded = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (sizeNeeded <= 0) return {};
    std::string utf8(static_cast<size_t>(sizeNeeded), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), sizeNeeded, nullptr, nullptr);
    return utf8;
}

// 見やすい数値表記へフォーマット（例: 11.0 / 12.5 / 0）
std::wstring FormatNumber(double value, bool alwaysDecimal) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.2f", value);
    std::wstring s(buf);
    while (!s.empty() && s.back() == L'0') {
        s.pop_back();
    }
    if (!s.empty() && s.back() == L'.') {
        if (alwaysDecimal) {
            s.push_back(L'0');
        } else {
            s.pop_back();
        }
    }
    return s.empty() ? L"0" : s;
}

} // namespace

std::wstring ConfigManager::GetModuleDirectory(HMODULE moduleHandle) {
    std::vector<wchar_t> buffer(MAX_PATH, L'\0');
    DWORD len = GetModuleFileNameW(moduleHandle, buffer.data(), static_cast<DWORD>(buffer.size()));
    while (len == buffer.size() && buffer.size() < 32768) {
        buffer.resize(buffer.size() * 2, L'\0');
        len = GetModuleFileNameW(moduleHandle, buffer.data(), static_cast<DWORD>(buffer.size()));
    }
    std::wstring fullPath(buffer.data(), len);
    const size_t pos = fullPath.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L".";
    }
    return fullPath.substr(0, pos);
}

std::wstring ConfigManager::GetIniPath(HMODULE moduleHandle) {
    return GetModuleDirectory(moduleHandle) + L"\\uclock.ini";
}

UClockConfig ConfigManager::Load(const std::wstring& iniPath) {
    UClockConfig cfg;

    std::wstring content;
    if (!ReadTextFileAutoEncoding(iniPath, content)) {
        return cfg;
    }

    const IniMap ini = ParseIni(content);

    // [Format]
    cfg.pattern = GetStr(ini, L"Format", L"Pattern", cfg.pattern);
    cfg.locale = GetStr(ini, L"Format", L"Locale", cfg.locale);
    cfg.updateIntervalMs = std::clamp(GetInt(ini, L"Format", L"UpdateIntervalMs", cfg.updateIntervalMs), 100, 60000);

    // [Style]
    cfg.fontFamily = GetStr(ini, L"Style", L"FontFamily", cfg.fontFamily);
    cfg.fontSize = GetDouble(ini, L"Style", L"FontSize", cfg.fontSize);
    cfg.lineHeight = GetDouble(ini, L"Style", L"LineHeight", cfg.lineHeight);
    cfg.fontWeight = GetStr(ini, L"Style", L"FontWeight", cfg.fontWeight);
    cfg.marginLeft = GetDouble(ini, L"Style", L"MarginLeft", cfg.marginLeft);
    cfg.marginTop = GetDouble(ini, L"Style", L"MarginTop", cfg.marginTop);
    cfg.marginRight = GetDouble(ini, L"Style", L"MarginRight", cfg.marginRight);
    cfg.marginBottom = GetDouble(ini, L"Style", L"MarginBottom", cfg.marginBottom);
    cfg.relaxParentClip = (GetInt(ini, L"Style", L"RelaxParentClip", 1) != 0);

    // [Advanced]
    cfg.targetElementName = GetStr(ini, L"Advanced", L"TargetElementName", L"");
    cfg.enableLog = (GetInt(ini, L"Advanced", L"EnableLog", 0) != 0);
    cfg.dumpVisualTree = (GetInt(ini, L"Advanced", L"DumpVisualTree", 0) != 0);

    return cfg;
}

bool ConfigManager::Save(const std::wstring& iniPath, const UClockConfig& cfg) {
    std::wostringstream oss;
    oss << L"; ==============================================================================\r\n"
        << L"; UClock ポータブル設定ファイル (UTF-8)\r\n"
        << L"; 右クリックメニュー「時計の設定...」または手動編集→「設定を再読み込み」で反映されます。\r\n"
        << L"; ==============================================================================\r\n\r\n"
        << L"[Format]\r\n"
        << L"; 表示書式（改行は \\n を使用）\r\n"
        << L"Pattern=" << cfg.pattern << L"\r\n"
        << L"; 曜日の表記言語 (ja = 日〜土 / en = Sun〜Sat)\r\n"
        << L"Locale=" << (cfg.locale.empty() ? L"ja" : cfg.locale) << L"\r\n"
        << L"; 更新間隔（ミリ秒: 100〜60000）\r\n"
        << L"UpdateIntervalMs=" << std::clamp(cfg.updateIntervalMs, 100, 60000) << L"\r\n\r\n"
        << L"[Style]\r\n"
        << L"; フォント名（空欄の場合は Windows 標準フォントを維持）\r\n"
        << L"FontFamily=" << cfg.fontFamily << L"\r\n"
        << L"; フォントサイズ（pt相当、0以下で変更しない）\r\n"
        << L"FontSize=" << FormatNumber(cfg.fontSize, true) << L"\r\n"
        << L"; 行間（px単位、0以下で自動）\r\n"
        << L"LineHeight=" << FormatNumber(cfg.lineHeight, true) << L"\r\n"
        << L"; 文字の太さ (Light / Normal / Medium / SemiBold / Bold)\r\n"
        << L"FontWeight=" << (cfg.fontWeight.empty() ? L"Normal" : cfg.fontWeight) << L"\r\n"
        << L"; テキストの上下左右マージン（px）\r\n"
        << L"MarginLeft=" << FormatNumber(cfg.marginLeft, false) << L"\r\n"
        << L"MarginTop=" << FormatNumber(cfg.marginTop, false) << L"\r\n"
        << L"MarginRight=" << FormatNumber(cfg.marginRight, false) << L"\r\n"
        << L"MarginBottom=" << FormatNumber(cfg.marginBottom, false) << L"\r\n"
        << L"; 親コンテナの最大高さ・余白制限を自動緩和する (1=有効 / 0=無効)\r\n"
        << L"RelaxParentClip=" << (cfg.relaxParentClip ? 1 : 0) << L"\r\n\r\n"
        << L"[Advanced]\r\n"
        << L"; 特定の XAML 要素名を手動指定する場合に設定（通常は空欄）\r\n"
        << L"TargetElementName=" << cfg.targetElementName << L"\r\n"
        << L"; デバッグログを uclock.log へ出力する (1=有効 / 0=無効)\r\n"
        << L"EnableLog=" << (cfg.enableLog ? 1 : 0) << L"\r\n"
        << L"; XAML ビジュアルツリー要素名をログへダンプする (1=有効 / 0=無効)\r\n"
        << L"DumpVisualTree=" << (cfg.dumpVisualTree ? 1 : 0) << L"\r\n";

    const std::string utf8 = WideToUtf8(oss.str());
    std::ofstream ofs(iniPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    ofs.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    return ofs.good();
}

bool ConfigManager::EnsureDefaultIniExists(
    const std::wstring& iniPath,
    HMODULE moduleHandle,
    int resourceId) {
    // すでに設定ファイルが存在する場合は既存設定を保護して何もしない
    if (GetFileAttributesW(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }

    // 埋め込み RCDATA リソースからデフォルト uclock.ini を書き出す
    if (moduleHandle && resourceId > 0) {
        HRSRC hRes = FindResourceW(moduleHandle, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
        if (hRes) {
            HGLOBAL hData = LoadResource(moduleHandle, hRes);
            const DWORD size = SizeofResource(moduleHandle, hRes);
            if (hData && size > 0) {
                const void* ptr = LockResource(hData);
                if (ptr) {
                    std::ofstream ofs(iniPath, std::ios::binary | std::ios::trunc);
                    if (ofs.is_open()) {
                        ofs.write(static_cast<const char*>(ptr), static_cast<std::streamsize>(size));
                        if (ofs.good()) {
                            return true;
                        }
                    }
                }
            }
        }
    }

    // リソース取得不可時は構造体のデフォルト値から生成する
    return Save(iniPath, UClockConfig{});
}

} // namespace uclock

#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr int kOpenButton = 1001;
constexpr int kReportEdit = 1002;
constexpr std::size_t kReadLimit = 16 * 1024 * 1024;
constexpr std::size_t kMaxStrings = 250;
constexpr std::size_t kMaxPairs = 40;

HWND g_report = nullptr;

std::uint16_t ReadBe16(const unsigned char* bytes) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[0]) << 8) |
                                      static_cast<std::uint16_t>(bytes[1]));
}

std::uint32_t ReadBe32(const unsigned char* bytes) {
    return (static_cast<std::uint32_t>(bytes[0]) << 24) |
           (static_cast<std::uint32_t>(bytes[1]) << 16) |
           (static_cast<std::uint32_t>(bytes[2]) << 8) |
           static_cast<std::uint32_t>(bytes[3]);
}

std::uint16_t ReadLe16(const unsigned char* bytes) {
    return static_cast<std::uint16_t>(bytes[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[1]) << 8);
}

std::uint32_t ReadLe32(const unsigned char* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::wstring ToWide(const std::string& value) {
    if (value.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                            static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return L"Could not convert report text.";
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), length);
    return result;
}

bool IsPrintableUtf8(const unsigned char* bytes, std::size_t length) {
    if (length == 0 || length > static_cast<std::size_t>(INT_MAX)) return false;
    const int wide_length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                                 reinterpret_cast<const char*>(bytes),
                                                 static_cast<int>(length), nullptr, 0);
    if (wide_length <= 0) return false;
    std::wstring wide(static_cast<std::size_t>(wide_length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            reinterpret_cast<const char*>(bytes), static_cast<int>(length),
                            wide.data(), wide_length) <= 0)
        return false;
    return std::all_of(wide.begin(), wide.end(), [](wchar_t ch) { return iswprint(ch) != 0; });
}

bool IsKeyLike(const std::string& value) {
    if (value.size() < 4 || value[0] < 'a' || value[0] > 'z' || value.find('_') == std::string::npos)
        return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
    });
}

bool LooksLikeLocalizedText(const std::string& value) {
    if (IsKeyLike(value)) return false;
    return value.find(' ') != std::string::npos || value.find('!') != std::string::npos ||
           value.find('?') != std::string::npos || value.find('.') != std::string::npos ||
           value.find(',') != std::string::npos || value.find('\'') != std::string::npos ||
           value.find('\"') != std::string::npos;
}

std::string BuildReport(const std::filesystem::path& path) {
    std::error_code error;
    const auto full_size = std::filesystem::file_size(path, error);
    if (error) return "Could not read file size.\r\n";

    std::ifstream input(path, std::ios::binary);
    if (!input) return "Could not open the selected file.\r\n";

    const auto read_size = static_cast<std::size_t>(std::min<std::uintmax_t>(full_size, kReadLimit));
    std::vector<unsigned char> bytes(read_size);
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(input.gcount()));

    std::ostringstream report;
    report << "File: " << path.filename().string() << "\r\n"
           << "Full size: " << full_size << " bytes\r\n"
           << "Read-only prefix: " << bytes.size() << " bytes";
    if (full_size > bytes.size()) report << " (16 MiB safety limit)";
    report << "\r\n\r\nHeader (first 64 bytes):\r\n" << std::hex << std::setfill('0');

    const std::size_t header_size = std::min<std::size_t>(64, bytes.size());
    for (std::size_t i = 0; i < header_size; ++i) {
        if (i % 16 == 0) report << std::setw(8) << i << ": ";
        report << std::setw(2) << static_cast<unsigned int>(bytes[i]) << ' ';
        if (i % 16 == 15 || i + 1 == header_size) report << "\r\n";
    }

    if (bytes.size() >= 32 && bytes[0] == 'P' && bytes[1] == 'S' &&
        bytes[2] == 'A' && bytes[3] == 'R') {
        const auto major = ReadBe16(bytes.data() + 4);
        const auto minor = ReadBe16(bytes.data() + 6);
        const std::string compression(reinterpret_cast<const char*>(bytes.data() + 8), 4);
        const auto toc_size = ReadBe32(bytes.data() + 12);
        const auto entry_size = ReadBe32(bytes.data() + 16);
        const auto entry_count = ReadBe32(bytes.data() + 20);
        const auto block_size = ReadBe32(bytes.data() + 24);
        const auto flags = ReadBe32(bytes.data() + 28);
        const std::uint64_t entries_end = 32ULL +
            static_cast<std::uint64_t>(entry_size) * entry_count;
        const bool entries_fit = entries_end <= toc_size;
        const bool toc_fits_file = toc_size <= full_size;
        const bool table_even = entries_fit && ((toc_size - entries_end) % 2 == 0);

        report << std::dec << "\r\nPSARC archive header (observed fields):\r\n"
               << "Version: " << major << '.' << minor << "\r\n"
               << "Compression tag: " << compression << "\r\n"
               << "TOC size: " << toc_size << " bytes\r\n"
               << "Entry size: " << entry_size << " bytes\r\n"
               << "Entry count: " << entry_count << "\r\n"
               << "Nominal block size: " << block_size << " bytes\r\n"
               << "Flags: 0x" << std::hex << std::setw(8) << flags << std::dec << "\r\n"
               << "Entry table ends within TOC: " << (entries_fit ? "yes" : "no") << "\r\n"
               << "TOC ends within file: " << (toc_fits_file ? "yes" : "no") << "\r\n";
        if (table_even) {
            report << "Candidate 16-bit block-size entries: "
                   << (toc_size - entries_end) / 2 << "\r\n";
        } else if (entries_fit && toc_fits_file) {
            report << "Block-size table byte count is odd: yes (unexpected)\r\n";
        }
        report << "Complete TOC available in inspected prefix: "
               << (toc_fits_file && toc_size <= bytes.size() ? "yes" : "no") << "\r\n"
               << "These are header bounds only; archive entries are not extracted here.\r\n";
    }

    if (bytes.size() >= 0xB4 && bytes[0] == 'K' && bytes[1] == 'C' &&
        bytes[2] == 'A' && bytes[3] == 'P') {
        const std::uint64_t candidate_offset = ReadLe32(bytes.data() + 0x1C);
        const std::uint64_t candidate_count = ReadLe32(bytes.data() + 0xB0);
        constexpr std::uint64_t candidate_stride = 12;
        const std::uint64_t candidate_end = candidate_offset + candidate_count * candidate_stride;
        const bool candidate_fits_file = candidate_end <= full_size;
        const bool candidate_fits_prefix = candidate_end <= bytes.size();

        report << std::dec << "\r\nKCAP resource header (raw observations):\r\n"
               << "u16@0x04: " << ReadLe16(bytes.data() + 4) << "\r\n"
               << "u16@0x06: " << ReadLe16(bytes.data() + 6) << "\r\n"
               << "u32@0x18: " << ReadLe32(bytes.data() + 0x18) << "\r\n"
               << "u32@0x1c (candidate byte offset): 0x" << std::hex << candidate_offset << std::dec << "\r\n"
               << "u32@0x20: " << ReadLe32(bytes.data() + 0x20) << "\r\n"
               << "u32@0xb0 (candidate count): " << candidate_count << "\r\n"
               << "Candidate 12-byte region end: 0x" << std::hex << candidate_end << std::dec << "\r\n"
               << "Candidate region fits file: " << (candidate_fits_file ? "yes" : "no") << "\r\n"
               << "Candidate region fits inspected prefix: " << (candidate_fits_prefix ? "yes" : "no") << "\r\n"
               << "Candidate offset at/after observed 0xb4-byte probe boundary: " << (candidate_offset >= 0xB4 ? "yes" : "no") << "\r\n"
               << "Candidate offset 4-byte aligned: " << ((candidate_offset % 4) == 0 ? "yes" : "no") << "\r\n";

        if (!candidate_fits_file) {
            report << "Candidate rows not shown: calculated region exceeds file bounds.\r\n";
        } else if (!candidate_fits_prefix) {
            report << "Candidate rows not shown: calculated region is outside the 16 MiB inspection prefix.\r\n";
        } else if (candidate_count == 0) {
            report << "Candidate rows: none (count is zero).\r\n";
        } else {
            report << "Candidate rows (raw little-endian u32 triples; field meanings unknown):\r\n";
            const auto rows_to_show = std::min<std::uint64_t>(3, candidate_count);
            for (std::uint64_t i = 0; i < rows_to_show; ++i) {
                const auto* row = bytes.data() + candidate_offset + i * candidate_stride;
                report << "  [" << i << "] " << std::hex << std::setw(8) << ReadLe32(row) << ' '
                       << std::setw(8) << ReadLe32(row + 4) << ' '
                       << std::setw(8) << ReadLe32(row + 8) << std::dec << "\r\n";
            }
            if (candidate_count > rows_to_show) {
                report << "  ...\r\n";
                const std::uint64_t first_last = candidate_count - rows_to_show;
                for (std::uint64_t i = first_last; i < candidate_count; ++i) {
                    const auto* row = bytes.data() + candidate_offset + i * candidate_stride;
                    report << "  [" << i << "] " << std::hex << std::setw(8) << ReadLe32(row) << ' '
                           << std::setw(8) << ReadLe32(row + 4) << ' '
                           << std::setw(8) << ReadLe32(row + 8) << std::dec << "\r\n";
                }
            }
        }
        report << "These are candidate boundaries only; the KCAP layout and field meanings remain undecoded.\r\n";
    }

    report << "\r\nPrintable ASCII runs (8+ characters, first " << std::dec << kMaxStrings
           << "):\r\n";
    std::size_t found = 0;
    for (std::size_t i = 0; i < bytes.size() && found < kMaxStrings;) {
        if (bytes[i] < 0x20 || bytes[i] > 0x7e) {
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < bytes.size() && bytes[i] >= 0x20 && bytes[i] <= 0x7e) ++i;
        if (i - start >= 8) {
            report << "0x" << std::hex << start << "  ";
            for (std::size_t j = start; j < std::min(i, start + 180); ++j)
                report << static_cast<char>(bytes[j]);
            if (i - start > 180) report << "...";
            report << "\r\n";
            ++found;
        }
    }
    if (found == 0) report << "(none found in the scanned prefix)\r\n";

    struct StringField {
        std::size_t offset;
        std::string value;
    };
    std::vector<StringField> fields;
    for (std::size_t pos = 0; pos < bytes.size();) {
        const auto terminator = std::find(bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end(), 0);
        if (terminator == bytes.end()) break;
        const std::size_t end = static_cast<std::size_t>(terminator - bytes.begin());
        if (IsPrintableUtf8(bytes.data() + pos, end - pos))
            fields.push_back({pos, std::string(reinterpret_cast<const char*>(bytes.data() + pos), end - pos)});
        pos = end + 1;
    }

    struct TextKeyPair {
        StringField text;
        StringField key;
    };
    std::vector<TextKeyPair> pairs;
    for (std::size_t i = 1; i < fields.size(); ++i) {
        const auto& text = fields[i - 1];
        const auto& key = fields[i];
        if (!LooksLikeLocalizedText(text.value) || !IsKeyLike(key.value)) continue;
        pairs.push_back({text, key});
    }
    report << "\r\nLikely localized text -> key pairs (heuristic): " << std::dec << pairs.size() << "\r\n";
    for (std::size_t i = 0; i < std::min(kMaxPairs, pairs.size()); ++i) {
        const auto& pair = pairs[i];
        report << "0x" << std::hex << pair.text.offset << "  " << pair.text.value << "\r\n"
               << "0x" << pair.key.offset << "  " << pair.key.value << "\r\n";
        if (i + 1 < pairs.size()) {
            const std::size_t gap_start = pair.key.offset + pair.key.value.size() + 1;
            const std::size_t gap_end = pairs[i + 1].text.offset;
            if (gap_end >= gap_start && gap_end - gap_start <= 32) {
                report << "  candidate metadata gap: ";
                for (std::size_t byte = gap_start; byte < gap_end; ++byte)
                    report << std::setw(2) << static_cast<unsigned int>(bytes[byte]) << ' ';
                report << "\r\n";
            }
        }
    }
    if (pairs.empty()) report << "(none found in the scanned prefix)\r\n";
    report << "\r\nThis is a raw local-file inspection; no game data was changed or extracted.\r\n";
    return report.str();
}

void OpenResource(HWND owner) {
    wchar_t path[MAX_PATH]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFile = path;
    dialog.nMaxFile = MAX_PATH;
    dialog.lpstrFilter = L"Game resources (*.xpps;*.psarc;*.bsf)\0*.xpps;*.psarc;*.bsf\0All files (*.*)\0*.*\0\0";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"Inspect a local inFAMOUS resource";
    if (!GetOpenFileNameW(&dialog)) return;

    const std::string report = BuildReport(std::filesystem::path(path));
    const std::wstring wide_report = ToWide(report);
    SetWindowTextW(g_report, wide_report.c_str());
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE:
        CreateWindowW(L"BUTTON", L"Open local game resource...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                      12, 12, 220, 32, window,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kOpenButton)), nullptr, nullptr);
        g_report = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"Choose a local .xpps, .psarc, or .bsf file to inspect its header and readable strings.\r\n\r\nThe inspector does not modify the game folder.",
                                   WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE |
                                       ES_AUTOVSCROLL | ES_AUTOHSCROLL | ES_READONLY,
                                   12, 56, 850, 540, window,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kReportEdit)), nullptr, nullptr);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wparam) == kOpenButton) OpenResource(window);
        return 0;
    case WM_SIZE:
        if (g_report) MoveWindow(g_report, 12, 56, std::max(100, LOWORD(lparam) - 24),
                                  std::max(100, HIWORD(lparam) - 68), TRUE);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    const wchar_t class_name[] = L"InfamousAssetInspectorWindow";
    WNDCLASSW window_class{};
    window_class.hInstance = instance;
    window_class.lpfnWndProc = WindowProcedure;
    window_class.lpszClassName = class_name;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassW(&window_class)) return 1;

    HWND window = CreateWindowExW(0, class_name, L"inFAMOUS Second Son — Local Asset Inspector",
                                  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 900, 680,
                                  nullptr, nullptr, instance, nullptr);
    if (!window) return 1;
    ShowWindow(window, show_command);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}

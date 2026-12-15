#pragma once

#include <filesystem>
#include <memory>
#include <utility>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace Slic3r { namespace GUI { namespace ConnectImport {

inline std::string component(const std::string& value)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out += char(c);
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

inline std::string import_url(const std::filesystem::path& file, const std::string& name)
{
    const auto bytes = file.u8string();
    return "bambu-connect://import-file?path=" + component(std::string(bytes.begin(), bytes.end())) +
           "&name=" + component(name) + "&version=1.0.0";
}

// Own only our private copy. Connect may read it after ShellExecute returns.
struct Package {
    std::filesystem::path file;
    explicit Package(std::filesystem::path path) : file(std::move(path)) {}
    Package(const Package&) = delete;
    Package& operator=(const Package&) = delete;
    ~Package() {
        std::error_code ec;
        std::filesystem::remove(file, ec);
        std::filesystem::remove(file.parent_path(), ec); // only if empty
    }
};

#ifdef _WIN32
// GUI thread only. A successful dispatch is not confirmation from the printer.
inline bool open(const std::shared_ptr<Package>& package, const std::string& name)
{
    static std::vector<std::shared_ptr<Package>> pending;
    const auto url = import_url(package->file, name);
    const std::wstring uri(url.begin(), url.end()); // percent-encoded ASCII
    pending.push_back(package);
    if (reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr,
                                                 nullptr, SW_SHOWNORMAL)) > 32)
        return true;
    pending.pop_back();
    return false;
}
#endif

}}}

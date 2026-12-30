#include "host_paths.hpp"

#include <cstdlib>
#include <filesystem>
#include <system_error>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>

#include <vector>
#endif

namespace mymcli {

namespace {

std::string utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

} // namespace

std::string environment_variable(const char* name) {
#if defined(_WIN32)
    // The environment is in UTF-16 there, and a path in it need not be one
    // the narrow characters can say.
    const std::wstring wide_name(name, name + std::char_traits<char>::length(name));
    const DWORD size = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    if (size == 0) {
        return {};
    }
    std::wstring value(size, L'\0');
    const DWORD length = GetEnvironmentVariableW(wide_name.c_str(), value.data(), size);
    value.resize(length);
    return utf8(std::filesystem::path(value));
#else
    const char* const value = std::getenv(name); // NOLINT(concurrency-mt-unsafe): at start-up
    return value != nullptr ? std::string(value) : std::string();
#endif
}

std::string executable_directory() {
    std::error_code error;
#if defined(_WIN32)
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return utf8(std::filesystem::path(buffer).parent_path());
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size + 1);
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
        return {};
    }
    const std::filesystem::path path = std::filesystem::canonical(buffer.data(), error);
    return error ? std::string() : utf8(path.parent_path());
#else
    const std::filesystem::path path = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::string() : utf8(path.parent_path());
#endif
}

std::string user_cache_directory() {
#if defined(_WIN32)
    return environment_variable("LOCALAPPDATA");
#elif defined(__APPLE__)
    const std::string home = environment_variable("HOME");
    return home.empty() ? std::string() : home + "/Library/Caches";
#else
    const std::string cache = environment_variable("XDG_CACHE_HOME");
    if (!cache.empty()) {
        return cache;
    }
    const std::string home = environment_variable("HOME");
    return home.empty() ? std::string() : home + "/.cache";
#endif
}

} // namespace mymcli

//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "import_path.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <string_view>
#include <windows.h>
#elif defined(__APPLE__)
#include <climits>
#include <cstdint>
#include <mach-o/dyld.h>
#endif
#include <filesystem>
#include <optional>
#include <system_error>
std::filesystem::path executable_path() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return len == 0 || len == MAX_PATH ? std::filesystem::path{}
                                       : std::filesystem::path{std::wstring_view{buf, len}};
#elifdef __APPLE__
    char buf[PATH_MAX];
    uint32_t size = sizeof(buf);
    return _NSGetExecutablePath(buf, &size) == 0 ? std::filesystem::path{buf}
                                                 : std::filesystem::path{};
#else
    std::error_code err;
    std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", err);
    return err ? std::filesystem::path{} : exe;
#endif
}

extern "C" {

bool file_exists_on_import_path(const char* file_name, const char* importer_dir,
                                const bearc_args_t* args) {
    if (!file_name || !importer_dir) {
        return false;
    }

    std::filesystem::path fn(file_name);
    std::filesystem::path importer;

    if (importer_dir) {
        importer = std::filesystem::path(importer_dir);
    }

    return resolve_on_import_path(fn, importer, args).has_value();
}

} // extern "C"

std::optional<std::filesystem::path>
resolve_on_import_path(const std::filesystem::path& file_name,
                       const std::filesystem::path& importer_dir, const bearc_args_t* args,
                       const std::filesystem::path& bear_dir) {
    namespace fs = std::filesystem;
    std::error_code err;

    auto try_resolve = [&](const fs::path& candidate) -> std::optional<fs::path> {
        err.clear();

        if (!fs::is_regular_file(candidate, err) || err) {
            return std::nullopt;
        }

        fs::path canonical = fs::weakly_canonical(candidate, err);
        if (err) {
            return std::nullopt;
        }

        return canonical;
    };

    // check absolute path directly
    if (file_name.is_absolute()) {
        return try_resolve(file_name);
    }

    // std imports always resolve to the real std first
    if (!bear_dir.empty() && !file_name.empty() && *file_name.begin() == "std") {
        if (auto r = try_resolve(bear_dir / file_name)) {
            return r;
        }
    }

    // check importer directly
    if (!importer_dir.empty()) {
        if (auto r = try_resolve(importer_dir / file_name)) {
            return r;
        }
    }

    // search imported path with first match win
    for (size_t i = 0; i < args->import_path_cnt; ++i) {
        fs::path base(args->import_paths[i]);

        if (auto r = try_resolve(base / file_name)) {
            return r;
        }
    }

    if (!bear_dir.empty()) {
        return try_resolve(bear_dir / file_name);
    }

    return std::nullopt;
}

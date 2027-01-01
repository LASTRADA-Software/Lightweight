// SPDX-License-Identifier: Apache-2.0
//
// Shared plugin-discovery helper for dbtool, dbtool-gui, and any future
// tool that needs to enumerate migration plugins across one or more
// directories.
//
// Why this lives in `tools_shared`: both `dbtool` (CLI) and `dbtool-gui`
// (Qt frontend) need to scan the same set of directories with the same
// dedup rules. Keeping that logic in one place avoids the two binaries
// drifting apart when a user reports "the GUI shows different migrations
// than the CLI for the same profile".

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace Lightweight::Tools
{

/// One plugin file that survived the deduplication pass and is ready to be
/// handed to `PluginLoader`.
struct ResolvedPlugin
{
    /// Absolute or as-supplied path to the plugin file.
    std::filesystem::path path;

    /// Index into the original `dirs` span — i.e. which directory this
    /// winning file came from. Exposed so callers can correlate the result
    /// with the user-visible directory list (e.g. for diagnostic output).
    std::size_t dirIndex;
};

/// Scans every directory in `dirs` for shared libraries (`.so` / `.dll` /
/// `.dylib`) **whose file stem ends with the literal token `Plugin`** (e.g.
/// `FooPlugin.dll`, `SqlMigrationsPlugin.so`), deduplicates by filename, and
/// returns the surviving entries in load order.
///
/// Load order:
///   - Directories in the order of `dirs`; within one directory, by file name,
///     compared ordinally (code unit by code unit of the native path encoding,
///     so case-sensitively: `Zeta` sorts before `alpha`). The order a filesystem
///     lists a directory in is unspecified, so it is not used.
///   - A file that shadows a same-named one from an earlier directory takes the
///     position of the file it shadows.
///
/// Naming requirement:
///   - A file is only considered a plugin candidate when its stem ends in
///     `Plugin`. This is enforced **before** `LoadLibrary`/`dlopen`, so
///     neighbouring runtime DLLs (vcpkg-applocal deposits like `zlib1.dll`
///     or `bz2d.dll`, Qt6*.dll dropped next to a GUI tool, the C/C++
///     runtimes, ...) are never mapped into the host process just to be
///     skipped at the symbol-lookup step.
///   - The suffix check is **case-insensitive on Windows** (matching the
///     filesystem and `LoadLibraryW`) and **case-sensitive elsewhere**.
///
/// Deduplication rules:
///   - The filename (basename, including extension) is the dedup key. Two
///     files with the same filename in different directories are treated
///     as the same plugin.
///   - Filename comparison is **case-insensitive on Windows**, where the
///     filesystem and the dynamic loader both treat filenames that way,
///     and **case-sensitive on every other platform**.
///   - When the same filename is seen more than once, the file with the
///     newest `std::filesystem::last_write_time` wins.
///   - When two candidates share the same modification time (or a time
///     cannot be read), the directory that appears earlier in `dirs` wins.
///     This makes the user's directory ordering an effective tiebreaker.
///
/// Directories that don't exist or that aren't directories are skipped
/// with a single warning written to `std::cerr` (matching the behaviour
/// of dbtool's previous single-directory loader).
///
/// @param dirs          Ordered list of directories to scan.
/// @param logShadowed   Optional callback invoked once per discarded
///                      duplicate, and once per shared library that is not
///                      named like a plugin, with a single-line human-readable
///                      message. Pass an empty `std::function` (the
///                      default) to discard the messages — `dbtool`
///                      typically passes a sink that writes to `stderr`
///                      only when `--verbose` is set.
[[nodiscard]] std::vector<ResolvedPlugin> DiscoverPlugins(std::span<std::filesystem::path const> dirs,
                                                          std::function<void(std::string_view)> const& logShadowed = {});

} // namespace Lightweight::Tools

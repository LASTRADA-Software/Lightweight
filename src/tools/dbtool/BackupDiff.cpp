// SPDX-License-Identifier: Apache-2.0

#include "BackupDiff.hpp"

#include <Lightweight/SqlBackup/Common.hpp>
#include <Lightweight/SqlBackup/MsgPackChunkFormats.hpp>
#include <Lightweight/SqlBackup/Sha256.hpp>
#include <Lightweight/SqlBackup/SqlBackupFormats.hpp>
#include <Lightweight/SqlMigration.hpp>
#include <Lightweight/Zip/ZipPath.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wnullability-extension"
#endif
#include <zip.h>
#if defined(__clang__)
    #pragma clang diagnostic pop
#endif

namespace Lightweight::Tools
{

using Lightweight::SqlBackup::BackupValue;
using Lightweight::SqlBackup::ColumnBatch;
using Lightweight::SqlBackup::CreateMsgPackChunkReaderFromBuffer;
using Lightweight::SqlBackup::Sha256;
using Lightweight::SqlBackup::detail::ChunkDirectory;
using Lightweight::SqlBackup::detail::JoinNames;

namespace
{

    /// RAII wrapper around a `zip_t*` opened read-only, so the comparison stays exception-safe
    /// and we never leak a libzip handle on an early return.
    class ZipReader
    {
      public:
        explicit ZipReader(std::filesystem::path const& path)
        {
            int err = 0;
            _zip = zip_open(Lightweight::Zip::ZipPathUtf8(path).c_str(), ZIP_RDONLY, &err);
        }

        ZipReader(ZipReader const&) = delete;
        ZipReader& operator=(ZipReader const&) = delete;
        ZipReader(ZipReader&&) = delete;
        ZipReader& operator=(ZipReader&&) = delete;

        ~ZipReader()
        {
            if (_zip)
                zip_close(_zip);
        }

        [[nodiscard]] bool IsOpen() const noexcept
        {
            return _zip != nullptr;
        }

        [[nodiscard]] zip_t* Handle() const noexcept
        {
            return _zip;
        }

      private:
        zip_t* _zip = nullptr;
    };

    /// A single data chunk entry inside a backup archive.
    struct ChunkEntry
    {
        zip_uint64_t index = 0;
        zip_uint64_t size = 0;
    };

    /// Enumerates the data chunks per table from a backup archive.
    ///
    /// Table identity is taken from the `data/<folder>/NNNN.msgpack` entry-name prefix, where the
    /// folder is `<sanitized_table>`, or `<sanitized_schema>/<sanitized_table>` in a multi-schema archive,
    /// rather than from the names in `metadata.json`. The on-disk path is the *sanitized* table name (the
    /// backup writer replaces '.' with '_'); using it directly guarantees both archives are keyed
    /// the same way and sidesteps any schema/sanitization mismatch between the two metadata files.
    ///
    /// @param zip The opened archive.
    /// @return Map of sanitized table name -> its data chunk entries (in archive order).
    std::map<std::string, std::vector<ChunkEntry>> EnumerateTableChunks(zip_t* zip)
    {
        std::map<std::string, std::vector<ChunkEntry>> result;

        zip_int64_t const numEntries = zip_get_num_entries(zip, 0);
        for (auto const i: std::views::iota(zip_int64_t { 0 }, numEntries))
        {
            zip_stat_t stat;
            if (zip_stat_index(zip, static_cast<zip_uint64_t>(i), 0, &stat) < 0)
                continue;

            // The entries restore reads as chunks, and no others, so that archives compare as they restore.
            auto const directory = Lightweight::SqlBackup::detail::ChunkDirectoryOf(stat.name);
            if (!directory || !Lightweight::SqlBackup::detail::IsChunkFileName(stat.name))
                continue;

            result[std::string { *directory }].push_back(
                ChunkEntry { .index = static_cast<zip_uint64_t>(i), .size = stat.size });
        }

        return result;
    }

    /// Adds the tables that the metadata of an archive names to @p chunks, each without a chunk unless it has some: an empty
    /// table has no data entry. The key of a table is the folder of its chunks.
    ///
    /// @param zip The opened archive.
    /// @param chunks The data chunks per table.
    /// @param maxEntryBytes The largest entry to read.
    /// @return Whether the metadata could be read, or the archive has none.
    bool AddTablesOfMetadata(zip_t* zip, std::map<std::string, std::vector<ChunkEntry>>& chunks, std::size_t maxEntryBytes)
    {
        auto const index = zip_name_locate(zip, "metadata.json", 0);
        zip_stat_t stat;
        if (index < 0)
            return true;
        if (zip_stat_index(zip, static_cast<zip_uint64_t>(index), 0, &stat) < 0)
            return false;
        auto const text = SqlBackup::detail::ReadZipEntry<std::string>(
            zip, index, stat.size, SqlBackup::detail::MetadataEntryLimit(maxEntryBytes));
        if (!text)
            return false;
        try
        {
            for (auto const& [key, info]: SqlBackup::ParseSchema(*text))
                chunks.try_emplace(ChunkDirectory(info.schema, info.name));
        }
        catch (std::exception const&)
        {
            return false;
        }
        return true;
    }

    /// The table keys an ignore set resolves to, and the names that matched no table.
    struct ResolvedIgnoreTables
    {
        std::set<std::string> keys;
        std::vector<std::string> unmatched;
    };

    /// Returns the table keys of @p allTables that @p name names (see BackupDiff for the rules).
    std::vector<std::string> IgnoreTableCandidates(std::string const& name, std::set<std::string> const& allTables)
    {
        if (allTables.contains(name))
            return { name };
        if (auto const dot = name.find('.'); dot != std::string::npos)
        {
            auto qualified = ChunkDirectory(name.substr(0, dot), name.substr(dot + 1));
            if (allTables.contains(qualified))
                return { std::move(qualified) };
        }
        auto const sanitized = ChunkDirectory({}, name);
        std::vector<std::string> candidates;
        for (auto const& key: allTables)
        {
            auto const separator = key.rfind('/');
            auto const tablePart =
                separator == std::string::npos ? std::string_view { key } : std::string_view { key }.substr(separator + 1);
            if (tablePart == sanitized)
                candidates.push_back(key);
        }
        return candidates;
    }

    /// Maps each name of @p ignoreTables onto the table keys of @p allTables.
    /// @return The keys and unmatched names, or the error message for an ambiguous name.
    std::expected<ResolvedIgnoreTables, std::string> ResolveIgnoredTables(std::set<std::string> const& ignoreTables,
                                                                          std::set<std::string> const& allTables)
    {
        ResolvedIgnoreTables resolved;
        for (auto const& name: ignoreTables)
        {
            auto const candidates = IgnoreTableCandidates(name, allTables);
            if (candidates.size() > 1)
                return std::unexpected { std::format(
                    "--ignore-table {} is ambiguous; name one of: {}", name, JoinNames(candidates)) };
            if (candidates.empty())
                resolved.unmatched.push_back(name);
            else
                resolved.keys.insert(candidates.front());
        }
        return resolved;
    }

    /// Reads a zip entry fully into a byte buffer. Returns an empty optional on any read failure, and for
    /// an entry the archive declares larger than @p maxEntryBytes.
    std::optional<std::vector<uint8_t>> ReadEntryBytes(zip_t* zip, ChunkEntry const& entry, std::size_t maxEntryBytes)
    {
        auto data = SqlBackup::detail::ReadZipEntry<std::vector<uint8_t>>(
            zip, static_cast<zip_int64_t>(entry.index), entry.size, maxEntryBytes);
        if (!data)
            return std::nullopt;
        return std::move(*data);
    }

    /// Appends a length-prefixed, type-tagged encoding of one cell to `out`.
    ///
    /// Canonical encoding rationale: each cell is written as a single type tag byte followed by a
    /// length-prefixed payload, so two distinct values can never produce the same byte sequence by
    /// concatenation accident (e.g. string "12" then int 3 vs. string "123"). NULL gets its own tag
    /// with no payload. Numeric payloads are fixed-width little-endian so the encoding is stable and
    /// independent of how the value was originally textually formatted.
    void EncodeCell(std::string& out, BackupValue const& value)
    {
        auto appendLength = [&out](uint64_t n) {
            std::array<char, sizeof(uint64_t)> bytes {};
            std::memcpy(bytes.data(), &n, sizeof(n));
            out.append(bytes.data(), bytes.size());
        };
        auto appendRaw = [&out](void const* p, size_t n) {
            out.append(static_cast<char const*>(p), n);
        };

        std::visit(
            [&](auto const& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::monostate>)
                {
                    out.push_back('\x00'); // NULL tag, no payload
                }
                else if constexpr (std::is_same_v<T, bool>)
                {
                    out.push_back('\x01');
                    out.push_back(v ? '\x01' : '\x00');
                }
                else if constexpr (std::is_same_v<T, int64_t>)
                {
                    out.push_back('\x02');
                    appendRaw(&v, sizeof(v));
                }
                else if constexpr (std::is_same_v<T, double>)
                {
                    out.push_back('\x03');
                    appendRaw(&v, sizeof(v));
                }
                else if constexpr (std::is_same_v<T, std::string>)
                {
                    out.push_back('\x04');
                    appendLength(v.size());
                    appendRaw(v.data(), v.size());
                }
                else if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
                {
                    out.push_back('\x05');
                    appendLength(v.size());
                    appendRaw(v.data(), v.size());
                }
            },
            value);
    }

    /// Extracts the cell at (row, column) from a decoded `ColumnBatch` as a `BackupValue`,
    /// honoring the parallel null indicators. The typed column vectors run parallel to the
    /// null indicators (the chunk reader default-constructs a placeholder element for each NULL),
    /// so element `row` of the typed vector aligns with `nullIndicators[col][row]`.
    BackupValue CellAt(ColumnBatch const& batch, size_t col, size_t row)
    {
        if (col < batch.nullIndicators.size() && row < batch.nullIndicators[col].size() && batch.nullIndicators[col][row])
            return std::monostate {};

        return std::visit(
            [row](auto const& vec) -> BackupValue {
                using VecT = std::decay_t<decltype(vec)>;
                if constexpr (std::is_same_v<VecT, std::monostate>)
                    return std::monostate {};
                else
                {
                    if (row >= vec.size())
                        return std::monostate {}; // Defensive: malformed chunk
                    return BackupValue { vec[row] };
                }
            },
            batch.columns[col]);
    }

    /// Row-multiset of a single table, stored compactly as digest -> occurrence count.
    ///
    /// Performance: each row is encoded canonically (see `EncodeCell`) and hashed with SHA-256;
    /// only the 64-hex-char digest and a count are retained. This keeps memory proportional to the
    /// number of *distinct* rows (×~80 bytes) rather than the full row payload, so archives with
    /// millions of wide rows stay tractable. SHA-256 collisions between distinct rows are
    /// astronomically unlikely, so digest equality is treated as row equality.
    using RowMultiset = std::map<std::string, uint64_t>;

    /// Holds the result of folding one table's chunks into a row multiset.
    struct TableRowset
    {
        RowMultiset rows;
        uint64_t rowCount = 0;
        bool ok = true; ///< False if a chunk failed to read/decode.
    };

    /// Reads every chunk of one table from one archive and folds the rows into a multiset of
    /// per-row SHA-256 digests. Chunks are processed and released one at a time so we never hold
    /// the whole table (let alone the whole archive) in memory.
    TableRowset BuildTableRowset(zip_t* zip, std::vector<ChunkEntry> const& chunks, std::size_t maxEntryBytes)
    {
        TableRowset out;
        std::string rowEncoding;

        for (auto const& chunk: chunks)
        {
            auto bytes = ReadEntryBytes(zip, chunk, maxEntryBytes);
            if (!bytes)
            {
                out.ok = false;
                return out;
            }

            try
            {
                auto reader = CreateMsgPackChunkReaderFromBuffer(*bytes);
                ColumnBatch batch;
                while (reader->ReadBatch(batch))
                {
                    size_t const columnCount = batch.columns.size();
                    for (auto const row: std::views::iota(size_t { 0 }, batch.rowCount))
                    {
                        rowEncoding.clear();
                        for (auto const col: std::views::iota(size_t { 0 }, columnCount))
                            EncodeCell(rowEncoding, CellAt(batch, col, row));

                        Sha256 hasher;
                        hasher.Update(rowEncoding);
                        ++out.rows[Sha256::ToHex(hasher.Finalize())];
                        ++out.rowCount;
                    }
                }
            }
            catch (std::exception const&)
            {
                out.ok = false;
                return out;
            }
        }

        return out;
    }

    /// Computes how many row-occurrences appear only on one side of two multisets, and collects up
    /// to `maxExamples` digests that are present on the `left` side but missing/short on the right.
    struct MultisetDiff
    {
        uint64_t onlyInLeft = 0;
        uint64_t onlyInRight = 0;
        std::vector<std::string> leftExamples;
        std::vector<std::string> rightExamples;
    };

    MultisetDiff DiffMultisets(RowMultiset const& left, RowMultiset const& right, size_t maxExamples)
    {
        MultisetDiff diff;
        for (auto const& [digest, leftCount]: left)
        {
            auto const it = right.find(digest);
            uint64_t const rightCount = it != right.end() ? it->second : 0;
            if (leftCount > rightCount)
            {
                diff.onlyInLeft += leftCount - rightCount;
                if (diff.leftExamples.size() < maxExamples)
                    diff.leftExamples.push_back(digest);
            }
        }
        for (auto const& [digest, rightCount]: right)
        {
            auto const it = left.find(digest);
            uint64_t const leftCount = it != left.end() ? it->second : 0;
            if (rightCount > leftCount)
            {
                diff.onlyInRight += rightCount - leftCount;
                if (diff.rightExamples.size() < maxExamples)
                    diff.rightExamples.push_back(digest);
            }
        }
        return diff;
    }

    /// Compares one common table's row multiset across both archives and builds the resulting diff
    /// event (Identical / Differing / ReadError). Events are populated by assignment rather than
    /// designated initializers so omitting the kind-specific fields stays valid (and warning-free).
    BackupDiffEvent CompareCommonTable(zip_t* leftZip,
                                       zip_t* rightZip,
                                       std::vector<ChunkEntry> const& leftChunks,
                                       std::vector<ChunkEntry> const& rightChunks,
                                       std::string const& name,
                                       bool ignored,
                                       size_t maxExamples,
                                       std::size_t maxEntryBytes)
    {
        BackupDiffEvent event;
        event.table = name;
        event.ignored = ignored;

        auto const leftRowset = BuildTableRowset(leftZip, leftChunks, maxEntryBytes);
        auto const rightRowset = BuildTableRowset(rightZip, rightChunks, maxEntryBytes);
        if (!leftRowset.ok || !rightRowset.ok)
        {
            event.kind = BackupDiffEvent::Kind::ReadError;
            event.leftReadOk = leftRowset.ok;
            event.rightReadOk = rightRowset.ok;
            return event;
        }

        auto const diff = DiffMultisets(leftRowset.rows, rightRowset.rows, maxExamples);
        event.leftRowCount = leftRowset.rowCount;
        if (diff.onlyInLeft == 0 && diff.onlyInRight == 0)
        {
            event.kind = BackupDiffEvent::Kind::Identical;
            return event;
        }

        event.kind = BackupDiffEvent::Kind::Differing;
        event.rightRowCount = rightRowset.rowCount;
        event.onlyInLeft = diff.onlyInLeft;
        event.onlyInRight = diff.onlyInRight;
        event.leftExamples = diff.leftExamples;
        event.rightExamples = diff.rightExamples;
        return event;
    }

    /// @p ignored plus every table of @p allTables that is `schema_backups`, in any schema: the backup
    /// bookkeeping differs between any two backups, so it never fails a comparison.
    std::set<std::string> WithBackupRecordsIgnored(std::set<std::string> ignored, std::set<std::string> const& allTables)
    {
        for (auto const& name: allTables)
        {
            auto const separator = name.rfind('/');
            auto const table =
                separator == std::string::npos ? std::string_view { name } : std::string_view { name }.substr(separator + 1);
            if (table == SqlMigration::BackupRecordTableName)
                ignored.insert(name);
        }
        return ignored;
    }

} // namespace

BackupDiffResult BackupDiff(std::filesystem::path const& left,
                            std::filesystem::path const& right,
                            std::set<std::string> const& ignoreTables,
                            BackupDiffObserver* observer,
                            std::size_t maxEntryBytes)
{
    constexpr size_t MaxExamples = 3;

    auto const emit = [observer](BackupDiffEvent const& event) {
        if (observer)
            observer->OnEvent(event);
    };

    BackupDiffResult result;

    ZipReader leftZip(left);
    ZipReader rightZip(right);
    // Both opens are attempted so the caller can report exactly which archive failed.
    result.leftReadable = leftZip.IsOpen();
    result.rightReadable = rightZip.IsOpen();
    if (!result.leftReadable || !result.rightReadable)
    {
        result.archivesReadable = false;
        result.differenceFound = true;
        return result;
    }

    auto leftChunks = EnumerateTableChunks(leftZip.Handle());
    auto rightChunks = EnumerateTableChunks(rightZip.Handle());
    result.leftReadable = AddTablesOfMetadata(leftZip.Handle(), leftChunks, maxEntryBytes);
    result.rightReadable = AddTablesOfMetadata(rightZip.Handle(), rightChunks, maxEntryBytes);
    if (!result.leftReadable || !result.rightReadable)
    {
        result.archivesReadable = false;
        result.differenceFound = true;
        return result;
    }

    // Tables present in only one archive are themselves a difference.
    std::set<std::string> allTables;
    for (auto const& [name, _]: leftChunks)
        allTables.insert(name);
    for (auto const& [name, _]: rightChunks)
        allTables.insert(name);

    auto const resolvedIgnoreTables = ResolveIgnoredTables(ignoreTables, allTables);
    if (!resolvedIgnoreTables)
    {
        result.ignoreTableError = resolvedIgnoreTables.error();
        result.differenceFound = true;
        return result;
    }
    auto const ignored = WithBackupRecordsIgnored(resolvedIgnoreTables->keys, allTables);
    result.unmatchedIgnoreTables = resolvedIgnoreTables->unmatched;

    // Count a reported difference as either a hard failure or an (ignored) informational drift.
    auto const recordDifference = [&result](bool ignored) {
        if (ignored)
            ++result.ignoredDifferences;
        else
            result.differenceFound = true;
    };

    for (auto const& name: allTables)
    {
        bool const inLeft = leftChunks.contains(name);
        bool const inRight = rightChunks.contains(name);
        if (inLeft && inRight)
            continue; // Common tables are compared by row multiset below.

        bool const isIgnored = ignored.contains(name);
        BackupDiffEvent event;
        event.kind = inLeft ? BackupDiffEvent::Kind::OnlyInLeft : BackupDiffEvent::Kind::OnlyInRight;
        event.table = name;
        event.ignored = isIgnored;
        emit(event);
        recordDifference(isIgnored);
    }

    // Compare the row multiset of each common table, one table at a time on both sides.
    for (auto const& name: allTables)
    {
        if (!leftChunks.contains(name) || !rightChunks.contains(name))
            continue;

        ++result.comparedTables;
        bool const isIgnored = ignored.contains(name);
        auto const event = CompareCommonTable(leftZip.Handle(),
                                              rightZip.Handle(),
                                              leftChunks.at(name),
                                              rightChunks.at(name),
                                              name,
                                              isIgnored,
                                              MaxExamples,
                                              maxEntryBytes);
        emit(event);

        switch (event.kind)
        {
            case BackupDiffEvent::Kind::Identical:
                ++result.identicalTables;
                break;
            case BackupDiffEvent::Kind::ReadError:
                ++result.differingTables;
                result.differenceFound = true; // A read error is always a failure, never ignorable.
                break;
            case BackupDiffEvent::Kind::Differing:
                ++result.differingTables;
                recordDifference(isIgnored);
                break;
            case BackupDiffEvent::Kind::OnlyInLeft:
            case BackupDiffEvent::Kind::OnlyInRight:
                break; // Not produced by CompareCommonTable.
        }
    }

    return result;
}

} // namespace Lightweight::Tools

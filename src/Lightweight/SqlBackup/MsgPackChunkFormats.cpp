// SPDX-License-Identifier: Apache-2.0
#include "MsgPackChunkFormats.hpp"

#include <bit>
#include <cstdio>
#include <cstring>
#include <format>
#include <iostream>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>

#if defined(__GNUC__) || defined(__clang__)
    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
    #pragma GCC diagnostic ignored "-Wsign-compare"
    #pragma GCC diagnostic ignored "-Wunused-parameter"
    #pragma GCC diagnostic ignored "-Wunused-const-variable"
#endif

#if defined(__GNUC__) || defined(__clang__)
    #pragma GCC diagnostic pop
#endif

namespace Lightweight::SqlBackup
{

namespace
{

    // Helper to append a value to a column, promoting the column type if necessary.
    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    void AppendToColumn(ColumnBatch::ColumnData& colData, std::vector<bool>& nulls, BackupValue const& val)
    {
        // Handle NULL
        if (std::holds_alternative<std::monostate>(val))
        {
            nulls.push_back(true);
            std::visit(
                [](auto& vec) {
                    using VecT = std::decay_t<decltype(vec)>;
                    if constexpr (!std::is_same_v<VecT, std::monostate>)
                        vec.emplace_back(); // default construct
                },
                colData);
            return;
        }

        nulls.push_back(false);

        // Append logic
        std::visit(
            // NOLINTNEXTLINE(readability-function-cognitive-complexity)
            [&](auto&& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::monostate>)
                {
                    // LCOV_EXCL_START - Unreachable: monostate already handled before visitor call
                    return;
                    // LCOV_EXCL_STOP
                }
                else
                {
                    using VecT = std::vector<T>;

                    // 1. If column is unitialized, initialize with this type
                    if (std::holds_alternative<std::monostate>(colData))
                    {
                        colData = VecT {};
                        // Fill missing defaults if nulls were pushed before
                        auto& newVec = std::get<VecT>(colData);
                        // We already pushed 'v' via constructor? No, VecT{} is empty.
                        // We need to fill (nulls.size() - 1) defaults, then push v.
                        if (nulls.size() > 1)
                            newVec.resize(nulls.size() - 1);
                        newVec.push_back(v);
                        return;
                    }

                    // 2. If types match, append
                    if (auto* vec = std::get_if<VecT>(&colData))
                    {
                        vec->push_back(v);
                        return;
                    }

                    // 3. Mismatch - Promote
                    // Strategy: If everything can be represented as String (fallback), do that.
                    // Or if Int -> Double.

                    // Simple Fallback: Promote Column to String
                    // (Unless column is already String, then just promote Value to String)

                    std::vector<std::string> newStrVec;
                    bool colIsString = std::holds_alternative<std::vector<std::string>>(colData);

                    if (!colIsString)
                    {
                        // Convert existing column to string
                        std::visit(
                            [&](auto& existingVec) {
                                using ExVecT = std::decay_t<decltype(existingVec)>;
                                if constexpr (std::is_same_v<ExVecT, std::vector<std::string>>)
                                {
                                    // Already string (handled by outer check but safe here)
                                    newStrVec = std::move(existingVec);
                                }
                                else if constexpr (!std::is_same_v<ExVecT, std::monostate>)
                                {
                                    newStrVec.reserve(existingVec.size() + 1);
                                    for (auto const& elem: existingVec)
                                    {
                                        if constexpr (std::is_same_v<typename ExVecT::value_type, std::vector<uint8_t>>)
                                            newStrVec.emplace_back("<binary>"); // TODO: base64?
                                        else if constexpr (std::is_same_v<typename ExVecT::value_type, bool>)
                                            newStrVec.emplace_back(static_cast<bool>(elem) ? "true" : "false");
                                        else
                                            newStrVec.emplace_back(std::format("{}", elem));
                                    }
                                }
                            },
                            colData);

                        colData = std::move(newStrVec);
                    }

                    // Now append new value as string
                    auto& strVec = std::get<std::vector<std::string>>(colData);
                    if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
                        strVec.emplace_back("<binary>");
                    else
                        strVec.emplace_back(std::format("{}", v));
                }
            },
            val);
    }

    // --- MsgPack Implementation ---

    // Constants (Mirrored from msgpack spec/header for self-sufficiency in reader)
    namespace Mp
    {
#if defined(__GNUC__) || defined(__clang__)
    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wunused-const-variable"
#endif
        constexpr uint8_t Nil = 0xC0;
        constexpr uint8_t False = 0xC2;
        constexpr uint8_t True = 0xC3;
        constexpr uint8_t Bin8 = 0xC4;
        constexpr uint8_t Bin16 = 0xC5;
        constexpr uint8_t Bin32 = 0xC6;
        constexpr uint8_t Float32 = 0xCA;
        constexpr uint8_t Float64 = 0xCB;
        constexpr uint8_t Uint8 = 0xCC;
        constexpr uint8_t Uint16 = 0xCD;
        constexpr uint8_t Uint32 = 0xCE;
        constexpr uint8_t Uint64 = 0xCF;
        constexpr uint8_t Int8 = 0xD0;
        constexpr uint8_t Int16 = 0xD1;
        constexpr uint8_t Int32 = 0xD2;
        constexpr uint8_t Int64 = 0xD3;
        constexpr uint8_t Str8 = 0xD9;
        constexpr uint8_t Str16 = 0xDA;
        constexpr uint8_t Str32 = 0xDB;
        constexpr uint8_t Array16 = 0xDC;
        constexpr uint8_t Array32 = 0xDD;
        constexpr uint8_t Map16 = 0xDE;
        constexpr uint8_t Map32 = 0xDF;
#if defined(__GNUC__) || defined(__clang__)
    #pragma GCC diagnostic pop
#endif
    } // namespace Mp

    /// The most rows the writer puts into one batch; the reader refuses a column declaring more values.
    constexpr size_t MaxRowsPerBatch = 100'000;

    /// The most columns a batch may declare when the reader is not told its table's: as many as SQLite
    /// allows at most (SQL Server and PostgreSQL allow fewer).
    constexpr size_t MaxColumnsPerBatch = 32'767;

    class MsgPackChunkWriter: public ChunkWriter
    {
      public:
        explicit MsgPackChunkWriter(size_t limitBytes):
            limitBytes_(limitBytes)
        {
        }

        void WriteRow(std::span<BackupValue const> row) override
        {
            if (batch_.columns.empty())
            {
                batch_.columns.resize(row.size());
                batch_.nullIndicators.resize(row.size());
            }

            for (size_t i = 0; i < row.size(); ++i)
            {
                AppendToColumn(batch_.columns[i], batch_.nullIndicators[i], row[i]);

                // Track estimated size
                std::visit(
                    [&](auto&& arg) {
                        using T = std::decay_t<decltype(arg)>;
                        if constexpr (std::is_same_v<T, std::string>)
                            estimatedBytes_ += arg.size() + 5;
                        else if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
                            estimatedBytes_ += arg.size() + 5;
                        else if constexpr (std::is_same_v<T, std::monostate>)
                            estimatedBytes_ += 1;
                        else
                            estimatedBytes_ += 9; // 8 bytes + type
                    },
                    row[i]);
            }
            batch_.rowCount++;
        }

        // NOLINTNEXTLINE(readability-function-cognitive-complexity)
        std::string Flush() override
        {
            // Serialize batch_ to Packed Columnar MsgPack
            // Format: Array of Columns (each column is a Map)

            size_t numCols = batch_.columns.size();
            WriteArrayHeader(numCols);

            for (size_t i = 0; i < numCols; ++i)
            {
                // Write Column Map
                // { "t": type, "d": data, "n": nulls }
                // For simplicity, we just use a simplified format for now:
                // Map(3) or Map(2)

                auto& col = batch_.columns[i];
                auto& nulls = batch_.nullIndicators[i];

                WriteMapHeader(3);

                // 1. Type
                WriteString("t");
                std::visit(
                    [&](auto&& arg) {
                        using T = std::decay_t<decltype(arg)>;
                        if constexpr (std::is_same_v<T, std::monostate>)
                            WriteString("nil");
                        else if constexpr (std::is_same_v<T, std::vector<int64_t>>)
                            WriteString("i64");
                        else if constexpr (std::is_same_v<T, std::vector<double>>)
                            WriteString("f64");
                        else if constexpr (std::is_same_v<T, std::vector<std::string>>)
                            WriteString("str");
                        else if constexpr (std::is_same_v<T, std::vector<std::vector<uint8_t>>>)
                            WriteString("bin");
                        else if constexpr (std::is_same_v<T, std::vector<bool>>)
                            WriteString("bool");
                    },
                    col);

                // 2. Data
                WriteString("d");
                std::visit(
                    [&](auto&& arg) {
                        using T = std::decay_t<decltype(arg)>;
                        if constexpr (std::is_same_v<T, std::monostate>)
                        {
                            WriteNil();
                        }
                        else if constexpr (std::is_same_v<T, std::vector<int64_t>>)
                        {
                            // Packed Binary of 64-bit integers
                            WritePackedData(arg);
                        }
                        else if constexpr (std::is_same_v<T, std::vector<double>>)
                        {
                            WritePackedData(arg);
                        }
                        else if constexpr (std::is_same_v<T, std::vector<bool>>)
                        {
                            WriteBitPackedArray(arg);
                        }
                        else if constexpr (std::is_same_v<T, std::vector<std::string>>)
                        {
                            WriteArrayHeader(arg.size());
                            for (auto const& s: arg)
                                WriteString(s);
                        }
                        else if constexpr (std::is_same_v<T, std::vector<std::vector<uint8_t>>>)
                        {
                            WriteArrayHeader(arg.size());
                            for (auto const& bin: arg)
                            {
                                size_t const len = bin.size();
                                if (len <= 0xFF)
                                {
                                    WriteU8(Mp::Bin8);
                                    WriteU8(static_cast<uint8_t>(len));
                                }
                                else if (len <= 0xFFFF)
                                {
                                    WriteU8(Mp::Bin16);
                                    WriteBe(static_cast<uint16_t>(len));
                                }
                                else
                                {
                                    WriteU8(Mp::Bin32);
                                    WriteBe(static_cast<uint32_t>(len));
                                }
                                buffer_.insert(buffer_.end(), bin.begin(), bin.end());
                            }
                        }
                        else
                        {
                            // generic array
                            WriteArrayHeader(arg.size());
                            // ... implement if needed
                        }
                    },
                    col);

                // 3. Nulls (Packed Bits)
                WriteString("n");
                WriteBitPackedArray(nulls);
            }

            std::string s(reinterpret_cast<char const*>(buffer_.data()), buffer_.size());
            Clear();
            return s;
        }

        void Clear() override
        {
            buffer_.clear();
            batch_.Clear();
            estimatedBytes_ = 0;
        }

        [[nodiscard]] bool IsChunkFull() const override
        {
            return estimatedBytes_ >= limitBytes_ || buffer_.size() >= limitBytes_ || batch_.rowCount >= MaxRowsPerBatch;
        }

      private:
        size_t limitBytes_;
        std::vector<uint8_t> buffer_;
        ColumnBatch batch_;
        size_t estimatedBytes_ = 0;

        // ... helper write functions ...
        void WriteNil()
        {
            buffer_.push_back(Mp::Nil);
        }
        void WriteBool(bool b)
        {
            buffer_.push_back(b ? Mp::True : Mp::False);
        }
        void WriteU8(uint8_t v)
        {
            buffer_.push_back(v);
        }
        template <typename T>
        void WriteBe(T v)
        {
            if constexpr (std::is_floating_point_v<T>)
            {
                auto u = std::bit_cast<std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>>(v);
                WriteBe(u);
            }
            else
            {
                if constexpr (std::endian::native == std::endian::little)
                    v = std::byteswap(v);
                auto const* p = reinterpret_cast<uint8_t const*>(&v);
                buffer_.insert(buffer_.end(), p, p + sizeof(T));
            }
        }

        void WriteArrayHeader(size_t n)
        {
            if (n <= 15)
                WriteU8(static_cast<uint8_t>(0x90 | n));
            else if (n <= 0xFFFF)
            {
                WriteU8(Mp::Array16);
                WriteBe(static_cast<uint16_t>(n));
            }
            else
            {
                // LCOV_EXCL_START - Would require 65536+ columns, impractical in real usage
                WriteU8(Mp::Array32);
                WriteBe(static_cast<uint32_t>(n));
                // LCOV_EXCL_STOP
            }
        }

        void WriteMapHeader(size_t n)
        {
            if (n <= 15)
                WriteU8(static_cast<uint8_t>(0x80 | n));
            // LCOV_EXCL_START - Column maps always have exactly 3 entries (t, d, n)
            else if (n <= 0xFFFF)
            {
                WriteU8(Mp::Map16);
                WriteBe(static_cast<uint16_t>(n));
            }
            else
            {
                WriteU8(Mp::Map32);
                WriteBe(static_cast<uint32_t>(n));
            }
            // LCOV_EXCL_STOP
        }

        void WriteString(std::string_view s)
        {
            size_t n = s.size();
            if (n <= 31)
                WriteU8(static_cast<uint8_t>(0xA0 | n));
            else if (n <= 0xFF)
            {
                WriteU8(Mp::Str8);
                WriteU8(static_cast<uint8_t>(n));
            }
            else if (n <= 0xFFFF)
            {
                WriteU8(Mp::Str16);
                WriteBe(static_cast<uint16_t>(n));
            }
            else
            {
                WriteU8(Mp::Str32);
                WriteBe(static_cast<uint32_t>(n));
            }
            buffer_.insert(buffer_.end(), s.begin(), s.end());
        }

        template <typename T>
        void WritePackedData(std::vector<T> const& vec)
        {
            size_t const byteBytes = vec.size() * sizeof(T);
            if (byteBytes <= 0xFF)
            {
                WriteU8(Mp::Bin8);
                WriteU8(static_cast<uint8_t>(byteBytes));
            }
            else if (byteBytes <= 0xFFFF)
            {
                WriteU8(Mp::Bin16);
                WriteBe(static_cast<uint16_t>(byteBytes));
            }
            else
            {
                WriteU8(Mp::Bin32);
                WriteBe(static_cast<uint32_t>(byteBytes));
            }

            for (auto v: vec)
            {
                WriteBe(v); // Writes byteswapped value
            }
        }

        void WriteInt(size_t v)
        {
            if (v <= 0x7F)
            {
                WriteU8(static_cast<uint8_t>(v));
            }
            else if (v <= 0xFF)
            {
                WriteU8(Mp::Uint8);
                WriteU8(static_cast<uint8_t>(v));
            }
            else if (v <= 0xFFFF)
            {
                WriteU8(Mp::Uint16);
                WriteBe(static_cast<uint16_t>(v));
            }
            else if (v <= 0xFFFFFFFF)
            {
                WriteU8(Mp::Uint32);
                WriteBe(static_cast<uint32_t>(v));
            }
            else
            {
                // LCOV_EXCL_START - Would require count > 4 billion, impractical
                WriteU8(Mp::Uint64);
                WriteBe(static_cast<uint64_t>(v));
                // LCOV_EXCL_STOP
            }
        }

        void WriteBitPackedArray(std::vector<bool> const& vec)
        {
            WriteArrayHeader(2);
            WriteInt(vec.size());

            size_t const packedBytes = (vec.size() + 7) / 8;
            std::vector<uint8_t> packed(packedBytes, 0);
            for (size_t i = 0; i < vec.size(); ++i)
            {
                if (vec[i])
                    packed[i / 8] |= (1 << (7 - (i % 8)));
            }

            // Write Binary
            if (packedBytes <= 0xFF)
            {
                WriteU8(Mp::Bin8);
                WriteU8(static_cast<uint8_t>(packedBytes));
            }
            else if (packedBytes <= 0xFFFF)
            {
                WriteU8(Mp::Bin16);
                WriteBe(static_cast<uint16_t>(packedBytes));
            }
            else
            {
                // LCOV_EXCL_START - Would require 524288+ bools per column, impractical
                WriteU8(Mp::Bin32);
                WriteBe(static_cast<uint32_t>(packedBytes));
                // LCOV_EXCL_STOP
            }
            buffer_.insert(buffer_.end(), packed.begin(), packed.end());
        }
    };

    class MsgPackReaderBase: public ChunkReader
    {
      public:
        MsgPackReaderBase(uint8_t const* begin, uint8_t const* end, std::optional<size_t> columnCount = std::nullopt):
            cursor_(begin),
            end_(end),
            columnCount_(columnCount)
        {
        }

        bool ReadBatch(ColumnBatch& batch) override
        {
            if (cursor_ >= end_)
                return false;

            batch.Clear();

            // Bytes are left, so they must start the next batch: anything else is a damaged chunk,
            // which must not pass for its end (its rows would be lost without a trace).
            uint32_t len = 0;
            if (!ReadArrayHeader(len))
                throw std::runtime_error("Malformed data chunk: a batch does not start with a MsgPack array");
            // Each column takes at least one byte, so a count beyond the bytes left is damage, and must
            // not size the batch.
            RequireElements(len, "batch columns");
            if (!columnCount_ && len > MaxColumnsPerBatch)
                throw std::runtime_error(
                    std::format("Malformed data chunk: a batch declares {} columns, more than any table has", len));
            // An empty batch, which the writer emits for a chunk without rows, has no columns at all.
            if (columnCount_ && len != 0 && len != *columnCount_)
                throw std::runtime_error(std::format(
                    "Malformed data chunk: a batch declares {} columns, but its table has {}", len, *columnCount_));

            // Iterate columns
            batch.columns.resize(len);
            batch.nullIndicators.resize(len);

            for (auto const i: std::views::iota(uint32_t { 0 }, len))
                ReadColumn(batch.columns[i], batch.nullIndicators[i]);
            RequireEqualRowCounts(batch);

            // Populate rowCount
            if (!batch.columns.empty())
            {
                if (!batch.nullIndicators.empty())
                    batch.rowCount = batch.nullIndicators[0].size();
                else
                    batch.rowCount = 0; // LCOV_EXCL_LINE - Defensive: nullIndicators always populated by writer
            }
            else
            {
                batch.rowCount = 0; // LCOV_EXCL_LINE - Defensive: columns always present in valid data
            }
            return true;
        }

      protected:
        void SetRange(uint8_t const* begin, uint8_t const* end)
        {
            cursor_ = begin;
            end_ = end;
        }

      private:
        uint8_t const* cursor_ = nullptr;
        uint8_t const* end_ = nullptr;
        std::optional<size_t> columnCount_;
        size_t skipDepth_ = 0;

        /// Throws unless every column of @p batch holds as many values and NULL flags as its first column
        /// has NULL flags: the writer writes them so, and a reader would otherwise pad a short column of a
        /// large batch, doing work for rows the chunk does not hold.
        /// @param batch The batch read.
        static void RequireEqualRowCounts(ColumnBatch const& batch)
        {
            if (batch.nullIndicators.empty())
                return;
            auto const rows = batch.nullIndicators.front().size();
            auto const valueCount = [](ColumnBatch::ColumnData const& column) -> std::optional<size_t> {
                return std::visit(
                    [](auto const& values) -> std::optional<size_t> {
                        if constexpr (std::is_same_v<std::decay_t<decltype(values)>, std::monostate>)
                            return std::nullopt;
                        else
                            return values.size();
                    },
                    column);
            };
            for (auto const i: std::views::iota(size_t { 0 }, batch.nullIndicators.size()))
            {
                auto const values = valueCount(batch.columns[i]);
                if (batch.nullIndicators[i].size() != rows || (values && *values != rows))
                    throw std::runtime_error(std::format(
                        "Malformed data chunk: column {} of a batch does not hold the {} rows of its first", i + 1, rows));
            }
        }

        /// Reads one column map of a batch: its type, its values and its NULL flags.
        /// @param column Receives the values.
        /// @param nulls Receives the NULL flags.
        void ReadColumn(ColumnBatch::ColumnData& column, std::vector<bool>& nulls)
        {
            size_t mapLen = 0;
            ReadMapHeader(mapLen);

            std::string typeStr;
            for ([[maybe_unused]] auto const entry: std::views::iota(size_t { 0 }, mapLen))
            {
                std::string key = ReadString();
                if (key == "t")
                    typeStr = ReadString();
                else if (key == "d")
                    ReadColumnData(typeStr, column);
                else if (key == "n")
                    ReadBoolArray(nulls); // stored as bool array for now
                else
                    SkipValue();
            }
        }

        /// Reads the values of a column of type @p typeStr; skips those of an unknown type.
        /// @param typeStr The column's type, as its map names it.
        /// @param column Receives the values.
        void ReadColumnData(std::string_view typeStr, ColumnBatch::ColumnData& column)
        {
            if (typeStr == "i64")
                ReadPackedArray<int64_t>(column);
            else if (typeStr == "f64")
                ReadPackedArray<double>(column);
            else if (typeStr == "str")
                ReadStringArray(column);
            else if (typeStr == "bin")
                ReadBinaryArray(column);
            else if (typeStr == "bool")
                ReadBoolArray(column);
            else
                SkipValue(); // unknown type?
        }

        /// How deeply SkipValue() descends into nested arrays and maps before it calls the data damaged.
        static constexpr size_t MaxSkipDepth = 64;

        /// @return The bytes left to read.
        [[nodiscard]] size_t Remaining() const noexcept
        {
            return static_cast<size_t>(end_ - cursor_);
        }

        /// Throws unless @p count bytes are left to read.
        /// @param count The bytes about to be read or skipped.
        /// @param what What they hold, for the message.
        void RequireBytes(uint64_t count, std::string_view what) const
        {
            if (count > Remaining())
                throw std::out_of_range(std::format(
                    "MsgPackReader: {} declares {} bytes, but only {} are left in the chunk", what, count, Remaining()));
        }

        /// Throws unless @p count elements of at least one byte each can be left to read; checked before a
        /// count from the chunk sizes a container.
        /// @param count The number of elements the chunk declares.
        /// @param what What they are, for the message.
        void RequireElements(uint64_t count, std::string_view what) const
        {
            if (count > Remaining())
                throw std::out_of_range(
                    std::format("MsgPackReader: {} declares {} elements, but only {} bytes are left in the chunk",
                                what,
                                count,
                                Remaining()));
        }

        /// Throws unless @p count values fit in one batch: the writer ends a batch at MaxRowsPerBatch rows,
        /// so a column declaring more is damage, and must not size a container of that many values.
        /// @param count The number of values the chunk declares for one column.
        /// @param what What they are, for the message.
        static void RequireRows(uint64_t count, std::string_view what)
        {
            if (count > MaxRowsPerBatch)
                throw std::out_of_range(std::format(
                    "MsgPackReader: {} declares {} values, but a batch holds at most {}", what, count, MaxRowsPerBatch));
        }

        /// Moves past @p count bytes, which must be left.
        /// @param count The bytes to skip.
        void Advance(uint64_t count)
        {
            RequireBytes(count, "a skipped value");
            cursor_ += count;
        }

        template <typename T>
        T ReadBe()
        {
            if (sizeof(T) > Remaining())
                throw std::out_of_range("MsgPackReader: Unexpected EOF reading primitive");
            T val;
            std::memcpy(&val, cursor_, sizeof(T));
            cursor_ += sizeof(T);
            if constexpr (std::endian::native == std::endian::little)
                return std::byteswap(val);
            else
                return val;
        }

        bool ReadArrayHeader(uint32_t& len)
        {
            if (cursor_ >= end_)
                return false;
            uint8_t head = *cursor_;
            if ((head & 0xF0) == 0x90)
            {
                cursor_++;
                len = head & 0x0F;
                return true;
            }
            if (head == Mp::Array16)
            {
                cursor_++;
                len = ReadBe<uint16_t>();
                return true;
            }
            if (head == Mp::Array32)
            {
                cursor_++;
                len = ReadBe<uint32_t>();
                return true;
            }
            return false;
        }

        void ReadMapHeader(size_t& len)
        {
            if (cursor_ >= end_)
                throw std::out_of_range("MsgPackReader: Unexpected EOF in ReadMapHeader");
            uint8_t head = *cursor_;
            if ((head & 0xF0) == 0x80)
            {
                cursor_++;
                len = head & 0x0F;
                return;
            }
            if (head == Mp::Map16)
            {
                cursor_++;
                len = ReadBe<uint16_t>();
                return;
            }
            if (head == Mp::Map32)
            {
                // LCOV_EXCL_START - Would require 65536+ map entries, impractical
                cursor_++;
                len = ReadBe<uint32_t>();
                return;
                // LCOV_EXCL_STOP
            }
            throw std::runtime_error("Expected Map");
        }

        std::string ReadString()
        {
            if (cursor_ >= end_)
                throw std::out_of_range("MsgPackReader: Unexpected EOF in ReadString");
            uint8_t head = *cursor_;
            size_t len = 0;
            if ((head & 0xE0) == 0xA0)
            {
                cursor_++;
                len = head & 0x1F;
            }
            else if (head == Mp::Str8)
            {
                cursor_++;
                len = ReadBe<uint8_t>();
            }
            else if (head == Mp::Str16)
            {
                cursor_++;
                len = ReadBe<uint16_t>();
            }
            else if (head == Mp::Str32)
            {
                cursor_++;
                len = ReadBe<uint32_t>();
            }
            else
                throw std::runtime_error("Expected String");

            RequireBytes(len, "a string");
            std::string s(reinterpret_cast<char const*>(cursor_), len);
            cursor_ += len;
            return s;
        }

        /// Reads a column of 8-byte numbers, stored as one big-endian binary of whole elements.
        /// @tparam T The element type: int64_t or double.
        /// @param col Receives the values.
        template <typename T>
        void ReadPackedArray(ColumnBatch::ColumnData& col)
        {
            static_assert(sizeof(T) == sizeof(uint64_t));
            if (cursor_ >= end_)
                throw std::out_of_range("MsgPackReader: Unexpected EOF in a packed number column");

            uint8_t const head = *cursor_++;
            uint32_t bytes = 0;
            if (head == Mp::Bin8)
                bytes = ReadBe<uint8_t>();
            else if (head == Mp::Bin16)
                bytes = ReadBe<uint16_t>();
            else if (head == Mp::Bin32)
                bytes = ReadBe<uint32_t>();
            else
                throw std::runtime_error("MsgPackReader: a packed number column is not a binary");

            if (bytes % sizeof(T) != 0)
                throw std::runtime_error(std::format(
                    "MsgPackReader: a packed number column holds {} bytes, which is not a whole number of values", bytes));
            RequireBytes(bytes, "a packed number column");
            RequireRows(bytes / sizeof(T), "a packed number column");

            auto vec = std::vector<T>(bytes / sizeof(T));
            for (auto& value: vec)
            {
                auto raw = uint64_t {};
                std::memcpy(&raw, cursor_, sizeof(raw));
                cursor_ += sizeof(raw);
                if constexpr (std::endian::native == std::endian::little)
                    raw = std::byteswap(raw);
                value = std::bit_cast<T>(raw);
            }
            col = std::move(vec);
        }

        void ReadStringArray(ColumnBatch::ColumnData& col)
        {
            uint32_t len = 0;
            if (!ReadArrayHeader(len))
                throw std::out_of_range("MsgPackReader: Unexpected EOF in ReadStringArray");
            RequireElements(len, "a string column");
            RequireRows(len, "a string column");

            std::vector<std::string> vec;
            vec.reserve(len);
            for (uint32_t i = 0; i < len; ++i)
                vec.push_back(ReadString());
            col = std::move(vec);
        }

        std::vector<uint8_t> ReadBinary()
        {
            if (cursor_ >= end_)
                throw std::out_of_range("MsgPackReader: Unexpected EOF in ReadBinary");

            uint8_t head = *cursor_;
            size_t len = 0;
            if (head == Mp::Bin8)
            {
                cursor_++;
                len = ReadBe<uint8_t>();
            }
            else if (head == Mp::Bin16)
            {
                cursor_++;
                len = ReadBe<uint16_t>();
            }
            else if (head == Mp::Bin32)
            {
                cursor_++;
                len = ReadBe<uint32_t>();
            }
            else
                throw std::runtime_error("Expected Binary");

            RequireBytes(len, "a binary value");

            std::vector<uint8_t> data(cursor_, cursor_ + len);
            cursor_ += len;
            return data;
        }

        void ReadBinaryArray(ColumnBatch::ColumnData& col)
        {
            uint32_t len = 0;
            if (!ReadArrayHeader(len))
                throw std::out_of_range("MsgPackReader: Unexpected EOF in ReadBinaryArray");
            RequireElements(len, "a binary column");
            RequireRows(len, "a binary column");

            std::vector<std::vector<uint8_t>> vec;
            vec.reserve(len);
            for (uint32_t i = 0; i < len; ++i)
                vec.push_back(ReadBinary());
            col = std::move(vec);
        }

        // Helper to peek without consuming
        [[nodiscard]] uint8_t Peek() const
        {
            if (cursor_ >= end_)
                throw std::out_of_range("MsgPackReader: Unexpected EOF in Peek");
            return *cursor_;
        }

        uint64_t ReadInt()
        {
            if (cursor_ >= end_)
                throw std::out_of_range("MsgPackReader: EOF in ReadInt");
            uint8_t head = *cursor_++;
            if (head <= 0x7F)
                return head;
            if (head == Mp::Uint8)
                return ReadBe<uint8_t>();
            if (head == Mp::Uint16)
                return ReadBe<uint16_t>();
            if (head == Mp::Uint32)
                return ReadBe<uint32_t>();
            if (head == Mp::Uint64)
                return ReadBe<uint64_t>(); // LCOV_EXCL_LINE - Would require count > 4 billion
            throw std::runtime_error("Expected Integer");
        }

        void ReadBoolArray(std::vector<bool>& vec)
        {
            uint32_t len = 0;
            if (!ReadArrayHeader(len))
                throw std::out_of_range("MsgPackReader: Unexpected EOF in ReadBoolArray");

            // Check for packed format: Array(2) [Int(Count), Bin(PackedBits)]
            // Legacy format: Array(N) [Bool, Bool, ...]
            // Distinguish by checking if first element is Integer or Bool.
            // If len != 2, it's likely legacy (unless we have exactly 2 bools).
            // If len == 2, we peek.

            bool isPacked = false;
            if (len == 2)
            {
                if (cursor_ < end_)
                {
                    uint8_t next = Peek();
                    // Legacy bool array must start with True(0xC3) or False(0xC2).
                    // If it starts with anything else (Integer), it's the packed format.
                    if (next != Mp::False && next != Mp::True)
                        isPacked = true;
                }
            }

            if (isPacked)
            {
                uint64_t const elementCount = ReadInt();
                std::vector<uint8_t> const packed = ReadBinary();
                // The bits must be there: a larger count would read past the packed bytes.
                if (elementCount > packed.size() * uint64_t { 8 })
                    throw std::runtime_error(
                        std::format("MsgPackReader: a packed boolean column declares {} values, but holds bits for {}",
                                    elementCount,
                                    packed.size() * 8));
                RequireRows(elementCount, "a boolean column");

                vec.resize(elementCount);
                for (size_t i = 0; i < elementCount; ++i)
                {
                    uint8_t byte = packed[i / 8];
                    // Unpack high-bit first
                    bool b = (byte >> (7 - (i % 8))) & 1;
                    vec[i] = b;
                }
            }
            else
            {
                RequireElements(len, "a boolean column");
                RequireRows(len, "a boolean column");
                vec.resize(len);
                for (uint32_t i = 0; i < len; ++i)
                {
                    if (cursor_ >= end_)
                        throw std::out_of_range("MsgPackReader: Unexpected EOF in boolean array");
                    uint8_t h = *cursor_++;
                    vec[i] = (h == Mp::True);
                }
            }
        }

        void ReadBoolArray(ColumnBatch::ColumnData& col)
        {
            std::vector<bool> vec;
            ReadBoolArray(vec);
            col = std::move(vec);
        }

        /// Skips @p count values: the elements of an array, or twice the entries of a map.
        /// @param count The number of values, as the chunk declares it.
        void SkipValues(uint64_t count)
        {
            RequireElements(count, "a skipped array or map");
            if (skipDepth_ >= MaxSkipDepth)
                throw std::runtime_error(
                    std::format("MsgPackReader: values nested deeper than {} levels in a data chunk", MaxSkipDepth));
            ++skipDepth_;
            for ([[maybe_unused]] auto const _: std::views::iota(uint64_t { 0 }, count))
                SkipValue();
            --skipDepth_;
        }

        void SkipValue()
        {
            if (cursor_ >= end_)
                return;
            uint8_t head = *cursor_++;

            if (head <= 0x7F)
                return; // positive fixint
            if ((head & 0xE0) == 0xE0)
                return; // negative fixint
            if (head == Mp::Nil || head == Mp::False || head == Mp::True)
                return;

            if ((head & 0xE0) == 0xA0)
            { // fixstr
                Advance(head & 0x1F);
                return;
            }
            if ((head & 0xF0) == 0x90)
            { // fixarray
                SkipValues(head & 0x0F);
                return;
            }
            if ((head & 0xF0) == 0x80)
            { // fixmap
                SkipValues(uint64_t { head & 0x0FU } * 2);
                return;
            }

            switch (head)
            {
                case Mp::Bin8:
                case Mp::Str8:
                    Advance(ReadBe<uint8_t>());
                    break;
                case Mp::Bin16:
                case Mp::Str16:
                    Advance(ReadBe<uint16_t>());
                    break;
                case Mp::Bin32:
                case Mp::Str32:
                    Advance(ReadBe<uint32_t>());
                    break;
                case 0xCC: // uint8
                case 0xD0: // int8
                    Advance(1);
                    break;
                case 0xCD: // uint16
                case 0xD1: // int16
                    Advance(2);
                    break;
                case 0xCE: // uint32
                case 0xD2: // int32
                case 0xCA: // float32
                    Advance(4);
                    break;
                case 0xCF: // uint64
                case 0xD3: // int64
                case 0xCB: // float64
                    Advance(8);
                    break;

                case Mp::Array16: {
                    SkipValues(ReadBe<uint16_t>());
                    break;
                }
                case Mp::Array32: {
                    SkipValues(ReadBe<uint32_t>());
                    break;
                }
                case Mp::Map16: {
                    SkipValues(uint64_t { ReadBe<uint16_t>() } * 2);
                    break;
                }
                case Mp::Map32: {
                    SkipValues(uint64_t { ReadBe<uint32_t>() } * 2);
                    break;
                }
                case 0xD4:
                    Advance(2);
                    break; // fixext 1: type(1) + data(1)
                case 0xD5:
                    Advance(3);
                    break; // fixext 2: type(1) + data(2)
                case 0xD6:
                    Advance(5);
                    break; // fixext 4: type(1) + data(4)
                case 0xD7:
                    Advance(9);
                    break; // fixext 8: type(1) + data(8)
                case 0xD8:
                    Advance(17);
                    break; // fixext 16: type(1) + data(16)
                case 0xC7:
                    Advance(ReadBe<uint8_t>());
                    Advance(1);
                    break; // ext8 (+1 for type)
                case 0xC8:
                    Advance(ReadBe<uint16_t>());
                    Advance(1);
                    break; // ext16
                case 0xC9:
                    Advance(ReadBe<uint32_t>());
                    Advance(1);
                    break; // ext32
                default:
                    throw std::runtime_error(std::format("Unknown msgpack header in SkipValue: {:02X}", head));
            }
        }
    };

    // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes)
    class MsgPackChunkReader: public MsgPackReaderBase
    {
      public:
        explicit MsgPackChunkReader(std::istream& input):
            MsgPackReaderBase(nullptr, nullptr)
        {
            input.seekg(0, std::ios::end);
            auto const size = input.tellg();
            if (size > 0)
            {
                input.seekg(0, std::ios::beg);
                buffer_.resize(static_cast<size_t>(size));
                input.read(reinterpret_cast<char*>(buffer_.data()), size);
            }
            SetRange(buffer_.data(), buffer_.data() + buffer_.size());
        }

      private:
        std::vector<uint8_t> buffer_;
    };

    /// Zero-copy MsgPack chunk reader that reads from an externally-owned buffer.
    ///
    /// This class is similar to MsgPackChunkReader but does not copy the input buffer.
    /// The caller must ensure the buffer remains valid for the lifetime of this reader.
    class MsgPackChunkReaderFromBuffer: public MsgPackReaderBase
    {
      public:
        MsgPackChunkReaderFromBuffer(std::span<uint8_t const> buffer, std::optional<size_t> columnCount):
            MsgPackReaderBase(buffer.data(), buffer.data() + buffer.size(), columnCount)
        {
        }
    };

} // namespace

std::unique_ptr<ChunkWriter> CreateMsgPackChunkWriter(size_t limitBytes)
{
    return std::make_unique<MsgPackChunkWriter>(limitBytes);
}

std::unique_ptr<ChunkReader> CreateMsgPackChunkReader(std::istream& input)
{
    return std::make_unique<MsgPackChunkReader>(input);
}

std::unique_ptr<ChunkReader> CreateMsgPackChunkReaderFromBuffer(std::span<uint8_t const> buffer,
                                                                std::optional<std::size_t> columnCount)
{
    return std::make_unique<MsgPackChunkReaderFromBuffer>(buffer, columnCount);
}

} // namespace Lightweight::SqlBackup

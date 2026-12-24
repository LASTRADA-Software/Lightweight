// SPDX-License-Identifier: Apache-2.0

#include "ZipEntry.hpp"

#include <format>
#include <utility>

namespace Lightweight::Zip
{

ZipEntry::ZipEntry(zip_file_t* file) noexcept:
    m_file { file }
{
}

ZipEntry::ZipEntry(ZipEntry&& other) noexcept:
    m_file { std::exchange(other.m_file, nullptr) }
{
}

ZipEntry& ZipEntry::operator=(ZipEntry&& other) noexcept
{
    if (this != &other)
    {
        Close();
        m_file = std::exchange(other.m_file, nullptr);
    }
    return *this;
}

ZipEntry::~ZipEntry() noexcept
{
    Close();
}

bool ZipEntry::IsOpen() const noexcept
{
    return m_file != nullptr;
}

std::expected<size_t, ZipError> ZipEntry::Read(std::span<uint8_t> buffer)
{
    if (!m_file)
        return std::unexpected(ZipError::Custom(ZipErrorCode::ReadFailed, "Entry is not open"));

    auto const bytesRead = zip_fread(m_file, buffer.data(), buffer.size());
    if (bytesRead < 0)
    {
        zip_error_t* error = zip_file_get_error(m_file);
        return std::unexpected(ZipError {
            .code = ZipErrorCode::ReadFailed,
            .libzipError = zip_error_code_zip(error),
            .message = zip_error_strerror(error),
        });
    }

    return static_cast<size_t>(bytesRead);
}

std::expected<std::vector<uint8_t>, ZipError> ZipEntry::ReadAll(size_t expectedSize, size_t maxBytes)
{
    if (!m_file)
        return std::unexpected(ZipError::Custom(ZipErrorCode::ReadFailed, "Entry is not open"));
    if (expectedSize > maxBytes)
        return std::unexpected(ZipError::Custom(
            ZipErrorCode::ReadFailed,
            std::format("the entry declares {} bytes, more than the {} bytes read for one entry", expectedSize, maxBytes)));

    std::vector<uint8_t> data;
    data.resize(expectedSize);

    auto filled = size_t { 0 };
    while (filled < expectedSize)
    {
        auto const read = Read(std::span { data }.subspan(filled));
        if (!read)
            return std::unexpected(read.error());
        if (*read == 0)
            break;
        filled += *read;
    }
    data.resize(filled);

    // libzip compares the entry's CRC with its content only when it reads the end of the entry.
    auto beyond = uint8_t {};
    auto const end = Read(std::span { &beyond, 1 });
    if (!end)
        return std::unexpected(end.error());
    if (filled == expectedSize && *end != 0)
        return std::unexpected(ZipError::Custom(
            ZipErrorCode::ReadFailed, std::format("the entry is longer than the {} bytes it declares", expectedSize)));

    return data;
}

void ZipEntry::Close() noexcept
{
    if (m_file)
    {
        zip_fclose(m_file);
        m_file = nullptr;
    }
}

} // namespace Lightweight::Zip

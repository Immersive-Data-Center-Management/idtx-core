// SPDX-FileCopyrightText: 2026 SAP SE or an SAP affiliate company and idtx-core contributors
// SPDX-License-Identifier: Apache-2.0
#include "SessionPersistence.h"

#include <array>
#include <cerrno>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <openssl/evp.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace idtx::session
{
namespace fs = std::filesystem;
namespace
{
bool SyncFile(const fs::path& path, std::string& error)
{
#ifdef _WIN32
    const int fd = _wopen(path.c_str(), _O_RDWR | _O_BINARY);
    if (fd < 0) { error = "cannot open file for durability barrier"; return false; }
    const int result = _commit(fd);
    _close(fd);
#else
    const int fd = ::open(path.c_str(), O_RDWR);
    if (fd < 0) { error = "cannot open file for durability barrier"; return false; }
    const int result = ::fsync(fd);
    ::close(fd);
#endif
    if (result != 0) { error = "file durability barrier failed"; return false; }
    return true;
}
}

std::string SessionPersistence::SourceRevision(const fs::path& source)
{
    std::ifstream input(source, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read source revision");
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("cannot initialize source digest");
    std::array<char, 65536> buffer;
    while (input)
    {
        input.read(buffer.data(), buffer.size());
        if (input.gcount() > 0 && EVP_DigestUpdate(digest.get(), buffer.data(),
                static_cast<std::size_t>(input.gcount())) != 1)
            throw std::runtime_error("cannot digest source");
    }
    if (!input.eof()) throw std::runtime_error("source read failed");
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes;
    unsigned length = 0;
    if (EVP_DigestFinal_ex(digest.get(), bytes.data(), &length) != 1)
        throw std::runtime_error("cannot finalize source digest");
    std::ostringstream encoded;
    encoded << "sha256:" << std::hex << std::setfill('0');
    for (unsigned i = 0; i < length; ++i) encoded << std::setw(2) << static_cast<unsigned>(bytes[i]);
    return encoded.str();
}

bool SessionPersistence::AtomicReplace(const fs::path& temporary, const fs::path& destination,
                                        std::string& error)
{
    if (!SyncFile(temporary, error)) return false;
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        error = "atomic replacement failed: " + std::to_string(GetLastError());
        return false;
    }
#else
    std::error_code ec;
    fs::rename(temporary, destination, ec);
    if (ec) { error = "atomic replacement failed: " + ec.message(); return false; }
    const fs::path directory = destination.parent_path().empty() ? fs::path(".") : destination.parent_path();
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) { error = "cannot open checkpoint directory"; return false; }
    const int result = ::fsync(fd);
    ::close(fd);
    if (result != 0) { error = "directory durability barrier failed"; return false; }
#endif
    return true;
}

bool SessionPersistence::WriteCheckpoint(const fs::path& destination,
                                          const nlohmann::json& document, std::string& error)
{
    const fs::path temporary = destination.string() + ".tmp";
    try
    {
        const std::string bytes = document.dump();
        if (bytes.size() > kMaxCheckpointBytes)
        {
            error = "checkpoint exceeds 64 MiB limit";
            return false;
        }
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            output.flush();
            if (!output) { error = "checkpoint write failed"; return false; }
        }
        return AtomicReplace(temporary, destination, error);
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}

nlohmann::json SessionPersistence::ReadCheckpoint(const fs::path& path)
{
    if (fs::file_size(path) > kMaxCheckpointBytes) throw std::runtime_error("checkpoint exceeds limit");
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read checkpoint");
    auto document = nlohmann::json::parse(input);
    if (document.at("format") != 1) throw std::runtime_error("unsupported checkpoint format");
    return document;
}
}

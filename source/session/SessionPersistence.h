// SPDX-FileCopyrightText: 2026 SAP SE or an SAP affiliate company and idtx-core contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <filesystem>
#include <string>
#include <nlohmann/json.hpp>

namespace idtx::session
{
// A checkpoint is a single atomic document containing metadata and the complete
// session-layer USDA. Publishing that document is the durable sequence boundary;
// the mutable sidecar is never used as recovery evidence. No live connections or
// presence state belong in this document.
class SessionPersistence
{
public:
    static constexpr std::size_t kMaxCheckpointBytes = 64u * 1024u * 1024u;
    static std::string SourceRevision(const std::filesystem::path& source);
    static bool AtomicReplace(const std::filesystem::path& temporary,
                              const std::filesystem::path& destination, std::string& error);
    static bool WriteCheckpoint(const std::filesystem::path& destination,
                                const nlohmann::json& document, std::string& error);
    static nlohmann::json ReadCheckpoint(const std::filesystem::path& path);
};
}

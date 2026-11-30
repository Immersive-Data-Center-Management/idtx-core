/**
 * @file SessionDto.h
 * @brief Request DTOs for the session endpoints.
 */
#pragma once

#include <string>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace idtx
{
namespace dto
{
/**
 * @brief Editing/runtime mode a session is created in.
 *
 * Serialized to/from JSON as a snake_case string:
 *   - @c SingleEdit           -> @c "single_edit"
 *   - @c SingleRuntime        -> @c "single_runtime"
 *   - @c CollaborativeEdit    -> @c "collaborative_edit"
 *   - @c CollaborativeRuntime -> @c "collaborative_runtime"
 *
 * Unknown tokens are rejected. Only omission of the mode field on the
 * legacy create endpoint retains the single_edit default.
 */
enum class SessionMode
{
    SingleEdit,
    SingleRuntime,
    CollaborativeEdit,
    CollaborativeRuntime,
};

inline void to_json(nlohmann::json& j, SessionMode mode)
{
    switch (mode)
    {
    case SessionMode::SingleEdit:
        j = "single_edit";
        return;
    case SessionMode::SingleRuntime:
        j = "single_runtime";
        return;
    case SessionMode::CollaborativeEdit:
        j = "collaborative_edit";
        return;
    case SessionMode::CollaborativeRuntime:
        j = "collaborative_runtime";
        return;
    }
    throw std::invalid_argument("Unknown session mode");
}

inline void from_json(const nlohmann::json& j, SessionMode& mode)
{
    const auto token = j.get<std::string>();
    if (token == "single_edit")
        mode = SessionMode::SingleEdit;
    else if (token == "single_runtime")
        mode = SessionMode::SingleRuntime;
    else if (token == "collaborative_edit")
        mode = SessionMode::CollaborativeEdit;
    else if (token == "collaborative_runtime")
        mode = SessionMode::CollaborativeRuntime;
    else
        throw std::invalid_argument("Unknown session mode: " + token);
}

/**
 * @brief Body of POST /api/v1/sessions.
 *
 * The @c mode field is optional and defaults to
 * @c SessionMode::SingleEdit when omitted. The @c auto_commit field is
 * optional and defaults to @c false; when true, the session's overrides are
 * merged back into the original USD file when the session is destroyed.
 *
 * @code{.json}
 * { "usd_file": "scenes/foo.usda", "mode": "collaborative_edit", "auto_commit": true }
 * @endcode
 */
struct CreateSessionRequest
{
    std::string usd_file;
    SessionMode mode = SessionMode::SingleEdit;
    bool auto_commit = false;
    std::string profile = "legacy";
    std::string persistence_policy = "ephemeral";
};

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(CreateSessionRequest, usd_file, mode, auto_commit, profile,
                                                persistence_policy)
} // namespace dto
} // namespace idtx

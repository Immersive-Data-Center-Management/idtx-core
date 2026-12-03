// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#include "RuntimePresence.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace idtx::session
{
namespace
{
bool Unsigned(const nlohmann::json& request, const char* field)
{
    return request.contains(field) && request[field].is_number_unsigned()
        && request[field].get<std::uint64_t>() != 0;
}
bool Vector(const nlohmann::json& value, std::size_t count, double limit)
{
    if (!value.is_array() || value.size() != count) return false;
    for (const auto& component : value)
    {
        if (!component.is_number()) return false;
        const double number = component.get<double>();
        if (!std::isfinite(number) || std::abs(number) > limit) return false;
    }
    return true;
}
}

RuntimePresence::Json RuntimePresence::Policy(const std::string& root)
{
    return {{"feature", "runtime_presence_v1"}, {"allowed_mode", "collaborative_runtime"},
            {"frame", "collaboration_root"}, {"root", root},
            {"units", "meters"}, {"up_axis", "Y"},
            {"rotation", "quaternion_xyzw"}, {"max_frame_bytes", kMaxFrameBytes},
            {"nodes", {"head", "left_hand", "right_hand"}},
            {"max_participants", kMaxParticipants}, {"max_pose_hz", kMaxPoseHz},
            {"max_requests_per_second", 60},
            {"lease_ms", 10000}, {"heartbeat_interval_ms", 3000},
            {"clock", "server_receive_time"}, {"persistent", false}};
}

bool RuntimePresence::ValidNodes(const Json& nodes)
{
    if (!nodes.is_object() || nodes.empty() || nodes.size() > 3) return false;
    for (const auto& [name, pose] : nodes.items())
    {
        if (name != "head" && name != "left_hand" && name != "right_hand") return false;
        if (!pose.is_object() || pose.size() != 2 || !pose.contains("position")
            || !pose.contains("rotation") || !Vector(pose["position"], 3, 100000.0)
            || !Vector(pose["rotation"], 4, 1.0)) return false;
        double norm = 0;
        for (const auto& component : pose["rotation"])
        { const double value = component.get<double>(); norm += value * value; }
        if (std::abs(norm - 1.0) > 0.01) return false;
    }
    return true;
}

RuntimePresence::Result RuntimePresence::Apply(
    const std::string& member, std::uint64_t incarnation, const Json& request,
    bool may_read, bool may_publish, Clock::time_point now)
{
    std::lock_guard lock(mutex_);
    Result result;
    if (!request.is_object() || !request.contains("type") || !request["type"].is_string())
    { result.error = "invalid_request"; return result; }
    const auto type = request["type"].get<std::string>();
    if (type == "presence.roster")
    {
        if (!may_read) { result.error = "permission_denied"; return result; }
        result.ok = true; result.reply = RosterLocked(); return result;
    }
    if (type != "presence.activate" && type != "presence.inactivate"
        && type != "presence.pose" && type != "presence.heartbeat")
    { result.error = "unsupported_operation"; return result; }
    if (!may_publish) { result.error = "permission_denied"; return result; }
    if (member.empty() || !Unsigned(request, "incarnation")
        || request["incarnation"].get<std::uint64_t>() != incarnation
        || !Unsigned(request, "generation"))
    { result.error = "stale_incarnation"; return result; }
    if (request.contains("participant_id") && request["participant_id"] != member)
    { result.error = "presence_ownership"; return result; }
    const auto generation = request["generation"].get<std::uint64_t>();
    auto found = participants_.find(member);
    if (type == "presence.activate")
    {
        if (found != participants_.end() && found->second.incarnation == incarnation
            && generation <= found->second.generation)
        { result.error = "stale_generation"; return result; }
        if (found == participants_.end() && participants_.size() >= kMaxParticipants)
        { result.error = "capacity_exceeded"; return result; }
        Participant next;
        next.incarnation = incarnation; next.generation = generation;
        next.active = true; next.expires = now + kLease;
        participants_[member] = std::move(next);
        ++revision_;
        result.ok = true;
        result.reply = {{"participant_id", member}, {"incarnation", incarnation},
                        {"generation", generation}, {"presence_ready", false}};
        result.event = RosterLocked();
        return result;
    }
    if (found == participants_.end() || !found->second.active
        || found->second.incarnation != incarnation || found->second.generation != generation
        || found->second.expires <= now)
    { result.error = "stale_incarnation"; return result; }
    auto& participant = found->second;
    if (type == "presence.inactivate")
    {
        participant.active = false; participant.nodes = Json::object(); ++revision_;
        result.ok = true; result.event = RosterLocked(); return result;
    }
    if (type == "presence.heartbeat")
    { participant.expires = now + kLease; result.ok = true; return result; }
    if (!Unsigned(request, "sequence") || !request.contains("nodes")
        || request.value("frame", std::string()) != "collaboration_root"
        || !ValidNodes(request["nodes"]))
    { result.error = "invalid_pose"; return result; }
    const auto sequence = request["sequence"].get<std::uint64_t>();
    if (sequence <= participant.sequence)
    { result.error = "stale_pose"; return result; }
    if (participant.sequence != 0 && now < participant.next_pose - kPoseInterval * (kPoseBurst - 1))
    { result.error = "rate_limited"; return result; }
    participant.next_pose = (participant.sequence == 0 ? now : std::max(now, participant.next_pose)) + kPoseInterval;
    participant.sequence = sequence;
    participant.expires = now + kLease; participant.nodes = request["nodes"];
    const auto received = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    result.ok = true;
    result.reply = {{"presence_ready", true}, {"sequence", sequence}};
    result.event = {{"type", "presence.pose"}, {"participant_id", member},
                    {"incarnation", incarnation}, {"generation", generation},
                    {"sequence", sequence}, {"frame", "collaboration_root"},
                    {"received_at_ms", received}, {"nodes", participant.nodes}};
    return result;
}

RuntimePresence::Json RuntimePresence::RosterLocked() const
{
    Json participants = Json::array();
    for (const auto& [id, value] : participants_)
        if (value.active) participants.push_back({{"participant_id", id},
            {"incarnation", value.incarnation}, {"generation", value.generation},
            {"sequence", value.sequence}, {"presence_ready", !value.nodes.empty()},
            {"nodes", value.nodes}});
    return {{"type", "presence.roster"}, {"roster_revision", revision_},
            {"participants", participants}};
}
RuntimePresence::Json RuntimePresence::Roster() const
{ std::lock_guard lock(mutex_); return RosterLocked(); }
RuntimePresence::Json RuntimePresence::Remove(const std::string& member)
{
    std::lock_guard lock(mutex_);
    if (!participants_.erase(member)) return Json::object();
    ++revision_; return RosterLocked();
}
RuntimePresence::Json RuntimePresence::Expire(Clock::time_point now)
{
    std::lock_guard lock(mutex_);
    bool changed = false;
    for (auto& [id, value] : participants_)
        if (value.active && value.expires <= now)
        { value.active = false; value.nodes = Json::object(); changed = true; }
    if (!changed) return Json::object();
    ++revision_; return RosterLocked();
}
std::vector<std::string> RuntimePresence::Members() const
{
    std::lock_guard lock(mutex_);
    std::vector<std::string> members;
    for (const auto& [id, value] : participants_) members.push_back(id);
    return members;
}
}

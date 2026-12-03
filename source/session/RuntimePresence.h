// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>

namespace idtx::session
{
// Transient transport state only. This type has no USD, journal or checkpoint
// dependency; it is intentionally excluded from session persistence.
class RuntimePresence
{
public:
    using Clock = std::chrono::steady_clock;
    using Json = nlohmann::json;
    struct Result
    {
        bool ok = false;
        std::string error;
        Json reply = Json::object();
        Json event = Json::object();
    };
    static constexpr std::size_t kMaxParticipants = 128;
    static constexpr std::size_t kMaxFrameBytes = 4096;
    static constexpr auto kLease = std::chrono::seconds(10);
    static constexpr unsigned kMaxPoseHz = 30;
    static constexpr unsigned kPoseBurst = 2;
    static constexpr auto kPoseInterval =
        std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(1)) / kMaxPoseHz;

    // Identity/incarnation come from the authenticated membership, never
    // from the pose frame. Every publication also carries a generation.
    Result Apply(const std::string& member, std::uint64_t incarnation,
                 const Json& request, bool may_read, bool may_publish,
                 Clock::time_point now = Clock::now());
    Json Remove(const std::string& member);
    Json Expire(Clock::time_point now = Clock::now());
    Json Roster() const;
    std::vector<std::string> Members() const;
    static Json Policy(const std::string& root);
private:
    struct Participant
    {
        std::uint64_t incarnation = 0;
        std::uint64_t generation = 0;
        std::uint64_t sequence = 0;
        bool active = false;
        Clock::time_point expires{};
        // Virtual schedule: a two-pose burst absorbs receive-time jitter without
        // raising the sustained rate or accumulating credit during idle periods.
        Clock::time_point next_pose{};
        Json nodes = Json::object();
    };
    Json RosterLocked() const;
    static bool ValidNodes(const Json& nodes);
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Participant> participants_;
    std::uint64_t revision_ = 0;
};
}

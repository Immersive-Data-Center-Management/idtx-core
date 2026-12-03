// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#include <doctest/doctest.h>
#include "session/RuntimePresence.h"

using idtx::session::RuntimePresence;
using Json = nlohmann::json;

namespace
{
Json Activate(std::uint64_t incarnation = 7, std::uint64_t generation = 1)
{
    return {{"type", "presence.activate"}, {"incarnation", incarnation},
            {"generation", generation}};
}
Json Pose(std::uint64_t sequence = 1)
{
    return {{"type", "presence.pose"}, {"incarnation", std::uint64_t{7}},
            {"generation", std::uint64_t{1}}, {"sequence", sequence},
            {"frame", "collaboration_root"}, {"nodes", {
                {"head", {{"position", {0, 1.7, 0}}, {"rotation", {0, 0, 0, 1}}}}}}};
}
}

TEST_CASE("Runtime presence grants are independent and ownership is enforced")
{
    RuntimePresence presence;
    CHECK_FALSE(presence.Apply("alice", 7, Activate(), true, false).ok);
    CHECK(presence.Roster()["participants"].empty());
    CHECK(presence.Apply("alice", 7, Activate(), false, true).ok);
    CHECK_FALSE(presence.Apply("alice", 7, {{"type", "presence.roster"}}, false, true).ok);
    auto spoof = Pose(); spoof["participant_id"] = "bob";
    CHECK(presence.Apply("alice", 7, spoof, true, true).error == "presence_ownership");
    CHECK(presence.Apply("alice", 8, Pose(), true, true).error == "stale_incarnation");
    CHECK_FALSE(presence.Roster()["participants"][0]["presence_ready"].get<bool>());
}

TEST_CASE("Runtime presence validates all pose values before updating transient state")
{
    RuntimePresence presence;
    const auto now = RuntimePresence::Clock::now();
    REQUIRE(presence.Apply("alice", 7, Activate(), true, true, now).ok);
    auto bad = Pose(); bad["nodes"]["head"]["position"][0] = 100001;
    CHECK(presence.Apply("alice", 7, bad, true, true, now).error == "invalid_pose");
    bad = Pose(); bad["nodes"]["head"]["rotation"] = {0, 0, 0, 0};
    CHECK_FALSE(presence.Apply("alice", 7, bad, true, true, now).ok);
    bad = Pose(); bad["nodes"]["arbitrary_node"] = bad["nodes"]["head"];
    CHECK_FALSE(presence.Apply("alice", 7, bad, true, true, now).ok);
    bad = Pose(); bad["frame"] = "other_world";
    CHECK_FALSE(presence.Apply("alice", 7, bad, true, true, now).ok);
    CHECK(presence.Roster()["participants"][0]["sequence"] == 0);
    REQUIRE(presence.Apply("alice", 7, Pose(), true, true, now).ok);
    CHECK(presence.Roster()["participants"][0]["presence_ready"].get<bool>());
    CHECK(presence.Apply("alice", 7, Pose(), true, true, now + std::chrono::seconds(1)).error == "stale_pose");
    REQUIRE(presence.Apply("alice", 7, Pose(2), true, true, now).ok);
    CHECK(presence.Apply("alice", 7, Pose(3), true, true, now).error == "rate_limited");
    CHECK(presence.Apply("alice", 7, Pose(3), true, true, now + RuntimePresence::kPoseInterval).ok);
}

TEST_CASE("Runtime presence accepts the advertised 30 Hz pose rate with receive-time jitter")
{
    auto delay = std::chrono::milliseconds(0);
    SUBCASE("Evenly spaced poses") {}
    SUBCASE("Alternating receive-time jitter") { delay = std::chrono::milliseconds(10); }
    RuntimePresence presence;
    const auto now = RuntimePresence::Clock::now();
    REQUIRE(presence.Apply("alice", 7, Activate(), true, true, now).ok);
    const auto hz = RuntimePresence::Policy("/World")["max_pose_hz"].get<unsigned>();
    REQUIRE(hz == 30);
    for (std::uint64_t sequence = 1; sequence <= 300; ++sequence)
    {
        // Alternate network delay so adjacent frames sometimes arrive less
        // than one nominal interval apart, while maintaining a 30 Hz stream.
        const auto jitter = sequence % 2 == 0 ? delay : std::chrono::milliseconds(0);
        const auto received = now + std::chrono::nanoseconds(1000000000LL * (sequence - 1) / hz) + jitter;
        REQUIRE(presence.Apply("alice", 7, Pose(sequence), true, true, received).ok);
    }
    CHECK(presence.Roster()["participants"][0]["sequence"] == 300);
}

TEST_CASE("Runtime presence bounds pose bursts and sustained rates independently per participant")
{
    RuntimePresence presence;
    const auto now = RuntimePresence::Clock::now();
    REQUIRE(presence.Apply("alice", 7, Activate(), true, true, now).ok);
    REQUIRE(presence.Apply("bob", 7, Activate(), true, true, now).ok);
    REQUIRE(presence.Apply("alice", 7, Pose(1), true, true, now).ok);
    REQUIRE(presence.Apply("alice", 7, Pose(2), true, true, now).ok);
    const auto rejected = presence.Apply("alice", 7, Pose(3), true, true, now);
    CHECK(rejected.error == "rate_limited");
    CHECK(rejected.reply.empty());
    CHECK(rejected.event.empty());
    REQUIRE(presence.Apply("bob", 7, Pose(), true, true, now).ok);
    CHECK(presence.Apply("alice", 7, Pose(3), true, true,
        now + RuntimePresence::kPoseInterval - RuntimePresence::Clock::duration(1)).error == "rate_limited");
    REQUIRE(presence.Apply("alice", 7, Pose(3), true, true, now + RuntimePresence::kPoseInterval).ok);

    unsigned accepted = 0;
    for (std::uint64_t sequence = 4; sequence <= 63; ++sequence)
    {
        const auto received = now + RuntimePresence::kPoseInterval
            + std::chrono::nanoseconds(1000000000LL * (sequence - 3) / 60);
        const auto result = presence.Apply("alice", 7, Pose(sequence), true, true, received);
        if (result.ok) ++accepted;
        else CHECK(result.error == "rate_limited");
    }
    CHECK(accepted == 30);
}

TEST_CASE("Runtime presence idle time and new generations keep pose credit bounded")
{
    RuntimePresence presence;
    const auto now = RuntimePresence::Clock::now();
    REQUIRE(presence.Apply("alice", 7, Activate(), true, true, now).ok);
    REQUIRE(presence.Apply("alice", 7, Pose(1), true, true, now).ok);
    const auto later = now + std::chrono::seconds(5);
    REQUIRE(presence.Apply("alice", 7, Pose(2), true, true, later).ok);
    REQUIRE(presence.Apply("alice", 7, Pose(3), true, true, later).ok);
    CHECK(presence.Apply("alice", 7, Pose(4), true, true, later).error == "rate_limited");
    CHECK(presence.Roster()["participants"][0]["sequence"] == 3);

    REQUIRE(presence.Apply("alice", 7, Activate(7, 2), true, true, later).ok);
    auto next = Pose(); next["generation"] = std::uint64_t{2};
    CHECK(presence.Apply("alice", 7, next, true, true, later).ok);
}

TEST_CASE("Runtime presence expiry clears poses and generations prevent stale resurrection")
{
    RuntimePresence presence;
    const auto now = RuntimePresence::Clock::now();
    REQUIRE(presence.Apply("alice", 7, Activate(), true, true, now).ok);
    REQUIRE(presence.Apply("alice", 7, Pose(), true, true, now).ok);
    CHECK_FALSE(presence.Expire(now + std::chrono::seconds(11)).empty());
    CHECK(presence.Roster()["participants"].empty());
    CHECK_FALSE(presence.Apply("alice", 7, Pose(2), true, true, now + std::chrono::seconds(11)).ok);
    CHECK(presence.Apply("alice", 7, Activate(), true, true, now + std::chrono::seconds(11)).error == "stale_generation");
    CHECK(presence.Apply("alice", 7, Activate(7, 2), true, true, now + std::chrono::seconds(11)).ok);
    CHECK_FALSE(presence.Roster()["participants"][0]["presence_ready"].get<bool>());
    presence.Remove("alice");
    CHECK(presence.Roster()["participants"].empty());
    RuntimePresence recovered;
    CHECK(recovered.Roster()["participants"].empty());
}

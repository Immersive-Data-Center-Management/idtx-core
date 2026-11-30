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
    CHECK(presence.Apply("alice", 7, Pose(2), true, true, now).error == "rate_limited");
    CHECK(presence.Apply("alice", 7, Pose(2), true, true, now + std::chrono::milliseconds(34)).ok);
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

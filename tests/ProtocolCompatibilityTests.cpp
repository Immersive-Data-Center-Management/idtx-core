// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#include "thirdparty/doctest/doctest.h"

#include <string>
#include <idtx/proto/base.pb.h>

TEST_CASE("wire compatibility: pre-merge attribute frames retain their meaning")
{
    // Fixed wire fixtures, independent of the current generated bindings:
    // BaseMessage tags 16/17/18 with a nested prim_path of /World/Cube.
    const struct
    {
        const char* wire;
        idtxcore::BaseMessage::MessageCase type;
    } frames[] = {
        {"\x82\x01\x0d\x12\x0b/World/Cube", idtxcore::BaseMessage::kSetPrimAttributes},
        {"\x8a\x01\x0d\x0a\x0b/World/Cube", idtxcore::BaseMessage::kSetPrimAttributesBroadcast},
        {"\x92\x01\x0d\x0a\x0b/World/Cube", idtxcore::BaseMessage::kSetPrimAttributesAck},
    };
    for (const auto& frame : frames)
    {
        CAPTURE(frame.type);
        idtxcore::BaseMessage message;
        REQUIRE(message.ParseFromString(frame.wire));
        CHECK(message.message_case() == frame.type);
        CHECK(message.SerializeAsString() == frame.wire);
    }
}

TEST_CASE("wire compatibility: pre-merge membership epoch and receipts remain readable")
{
    // Tags 19/20/21 are part of the existing collaboration envelope and
    // retained receipt format, including receipts saved before this merge.
    const std::string wire = "\x9a\x01\x06" "member"
                             "\xa2\x01\x05" "epoch"
                             "\xaa\x01\x0a\x12\x08" "retained";
    idtxcore::BaseMessage message;
    REQUIRE(message.ParseFromString(wire));
    CHECK(message.origin_membership_id() == "member");
    CHECK(message.epoch() == "epoch");
    REQUIRE(message.has_mutation_receipt());
    CHECK(message.mutation_receipt().status() == "retained");
    CHECK(message.SerializeAsString() == wire);
}

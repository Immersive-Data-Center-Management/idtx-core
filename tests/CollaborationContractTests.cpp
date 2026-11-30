#include "thirdparty/doctest/doctest.h"
#include "session/CollaborationContract.h"

using idtx::session::CollaborationContract;
using idtx::dto::SessionMode;
using nlohmann::json;

TEST_CASE("session mode rejects unknown tokens but preserves legacy omission")
{
    CHECK_THROWS_AS(json("multiplayer").get<SessionMode>(),std::invalid_argument);
    CHECK_THROWS(json(nullptr).get<SessionMode>());
    CHECK_THROWS(json(42).get<SessionMode>());
    const auto legacy=json{{"usd_file","cube.usda"}}.get<idtx::dto::CreateSessionRequest>();
    CHECK(legacy.mode==SessionMode::SingleEdit);
    for(const auto mode:{SessionMode::SingleEdit,SessionMode::SingleRuntime,
                         SessionMode::CollaborativeEdit,SessionMode::CollaborativeRuntime})
        CHECK(json(mode).get<SessionMode>()==mode);
}

TEST_CASE("embedded membership binds principal mode features and expiry")
{
    CollaborationContract contract;
    contract.owner="alice";
    std::string error;
    const auto expiry=CollaborationContract::Now()+60;
    CHECK_FALSE(contract.Join("alice",expiry,SessionMode::CollaborativeRuntime,{},"observer",error));
    CHECK(error=="mode_mismatch");
    CHECK_FALSE(contract.Join("alice",expiry,contract.mode,{"runtime_presence_v1"},"observer",error));
    CHECK(error=="mode_mismatch");
    CHECK_FALSE(contract.Join("alice",expiry,contract.mode,{"unknown_feature"},"observer",error));
    CHECK(error=="unsupported_feature");
    CHECK_FALSE(contract.Join("alice",expiry,contract.mode,{},"participant",error));
    CHECK(error=="mode_mismatch");
    CHECK_FALSE(contract.Join("mallory",expiry,contract.mode,{},"observer",error));
    CHECK(error=="permission_denied");
    const auto member=contract.Join("alice",expiry,contract.mode,{},"observer",error);
    REQUIRE(member);
    CHECK_FALSE(contract.Bind(1,member->id,"mallory",expiry,error));
    CHECK_FALSE(contract.Bind(1,member->id,"alice",CollaborationContract::Now()-1,error));
    REQUIRE(contract.Bind(1,member->id,"alice",expiry,error));
    CHECK_FALSE(contract.Bind(2,member->id,"alice",expiry,error));
    CHECK(contract.Authorize(1,"edit"));
    REQUIRE(contract.Revoke(member->id));
    CHECK_FALSE(contract.Authorize(1,"read"));
}

TEST_CASE("embedded content policy applies equally to both collaborative modes")
{
    for(const auto mode:{SessionMode::CollaborativeEdit,SessionMode::CollaborativeRuntime})
    {
        CollaborationContract contract;
        contract.owner="alice";
        contract.mode=mode;
        contract.SetAcl({{"reader",{{"read",true}}}});
        std::string error;
        const auto expiry=CollaborationContract::Now()+60;
        const auto owner=contract.Join("alice",expiry,mode,{},"observer",error);
        const auto reader=contract.Join("reader",expiry,mode,{},"observer",error);
        REQUIRE(owner); REQUIRE(reader);
        REQUIRE(contract.Bind(1,owner->id,"alice",expiry,error));
        REQUIRE(contract.Bind(2,reader->id,"reader",expiry,error));
        CHECK(contract.AuthorizeMutation(1,"create","/World",error));
        CHECK(contract.AuthorizeMutation(1,"transform","/World/Cube",error));
        CHECK_FALSE(contract.AuthorizeMutation(1,"active","/World",error));
        CHECK_FALSE(contract.AuthorizeMutation(1,"transform","/WorldExtra/Cube",error));
        CHECK_FALSE(contract.AuthorizeMutation(1,"attributes","/World/../Other",error));
        CHECK_FALSE(contract.AuthorizeMutation(2,"create","/World",error));
        CHECK_FALSE(contract.PropertyAllowed("script:source"));
        CHECK_FALSE(contract.PropertyAllowed("references"));
        CHECK(contract.PropertyAllowed("primvars:displayColor"));
        const auto restored=CollaborationContract::FromMetadata(contract.Metadata());
        REQUIRE(restored);
        CHECK(restored->mode==mode);
        CHECK(restored->Rights("alice").manage);
        CHECK(restored->Rights("reader").read);
        CHECK_FALSE(restored->MembershipFor(1));
        CHECK_FALSE(restored->Bind(3,owner->id,"alice",expiry,error));
    }
}

TEST_CASE("runtime presence grants are independent of editing and membership capacity")
{
    CollaborationContract contract;
    contract.owner="alice";
    contract.mode=SessionMode::CollaborativeRuntime;
    contract.capacity=2;
    contract.SetAcl({{"player",{{"read",true},{"presence_publish",true},{"presence_read",true}}},
                     {"editor",{{"read",true},{"edit",true}}}});
    const auto expiry=CollaborationContract::Now()+60;
    std::string error;
    CHECK_FALSE(contract.Join("player",expiry,contract.mode,{},"participant",error));
    CHECK(error=="presence_feature_required");
    CHECK_FALSE(contract.Join("editor",expiry,contract.mode,{"runtime_presence_v1"},"participant",error));
    const auto player=contract.Join("player",expiry,contract.mode,{"runtime_presence_v1"},"participant",error);
    REQUIRE(player);
    REQUIRE(contract.Bind(1,player->id,"player",expiry,error));
    CHECK(contract.Authorize(1,"presence_publish"));
    CHECK_FALSE(contract.Authorize(1,"edit"));
    REQUIRE(contract.Join("editor",expiry,contract.mode,{},"observer",error));
    CHECK_FALSE(contract.Join("alice",expiry,contract.mode,{},"observer",error));
    CHECK(error=="session_full");
    REQUIRE(contract.Revoke(player->id));
    CHECK(contract.Join("alice",expiry,contract.mode,{},"observer",error));
}

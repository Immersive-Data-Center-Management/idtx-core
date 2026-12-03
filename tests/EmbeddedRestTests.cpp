#include "thirdparty/doctest/doctest.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include "controller/SessionController.h"
#include "controller/FileServingController.h"
#include "session/SessionManager.h"
#include "session/StageCatalog.h"
#include "support/HttpTestClient.h"
#include "support/TestServer.h"

namespace
{
using json=nlohmann::json;
struct Fixture
{
    std::filesystem::path directory=std::filesystem::temp_directory_path()/
        ("idtx_embedded_"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::shared_ptr<idtx::utils::UsdFileLocator> locator;
    std::shared_ptr<idtx::session::SessionManager> manager;
    std::unique_ptr<SessionController> controller;
    SessionController::Principal owner{true,"","alice",idtx::session::CollaborationContract::Now()+300};
    SessionController::Principal other{true,"","bob",idtx::session::CollaborationContract::Now()+300};
    Fixture()
    {
        std::filesystem::create_directories(directory/"uploads");
        locator=std::make_shared<idtx::utils::UsdFileLocator>((directory/"uploads").string(),(directory/"sessions").string());
        manager=std::make_shared<idtx::session::SessionManager>(*locator);
        controller=std::make_unique<SessionController>(manager);
    }
    ~Fixture()
    {
        controller.reset(); manager.reset();
        std::error_code ec; std::filesystem::remove_all(directory,ec);
    }
    crow::request Request(const json& body) { crow::request request; request.body=body.dump(); return request; }
    crow::response CreateStage(const std::string& key="create-world")
    {
        return controller->CreateStage(Request({{"name","My world"},{"template","empty"},{"idempotency_key",key}}),owner);
    }
};
}

TEST_CASE("stage catalog reports only root-layer authored meters per unit")
{
    Fixture fixture;
    const auto write=[&](const std::string& name,const std::string& metadata,const std::string& prims) {
        std::ofstream(fixture.directory/"uploads"/name)
            << "#usda 1.0\n(\n" << metadata << "\n)\n" << prims << "\n";
    };
    write("millimeters.usda","defaultPrim = \"Scene\"\nmetersPerUnit = 0.001",
          "def Xform \"Scene\" {}");
    write("centimeters.usda","metersPerUnit = 0.01","def Xform \"World\" {}");
    write("no-units.usda","defaultPrim = \"World\"","def Xform \"World\" {}");
    write("prim-units.usda","defaultPrim = \"World\"",
          "def Xform \"World\" {\n    custom double metersPerUnit = 5\n}");
    write("sublayer-units.usda","subLayers = [@millimeters.usda@]","def Xform \"World\" {}");
    write("root-units.usda","subLayers = [@millimeters.usda@]\nmetersPerUnit = 1",
          "def Xform \"World\" {}");
    const json expected={{"millimeters.usda",0.001},{"centimeters.usda",0.01},{"no-units.usda",nullptr},
                         {"prim-units.usda",nullptr},{"sublayer-units.usda",nullptr},{"root-units.usda",1.0}};

    const auto response=fixture.controller->GetStages(crow::request{},fixture.owner);
    REQUIRE(response.code==200);
    const auto catalog=json::parse(response.body);
    CHECK(catalog.at("total")==expected.size());
    REQUIRE(catalog.at("stages").size()==expected.size());
    for(const auto& stage:catalog.at("stages"))
    {
        const auto file=stage.at("usd_file").get<std::string>();
        INFO(file);
        REQUIRE(expected.contains(file));
        for(const auto& reason:stage.at("eligibility_reasons"))
            CHECK(reason!="stage_open_failed");
        CHECK(stage.at("meters_per_unit")==expected.at(file));
    }
}

TEST_CASE("stage creation is durable idempotent and enforces raw file ACLs")
{
    Fixture fixture;
    auto created=fixture.CreateStage();
    REQUIRE(created.code==201);
    const auto stage=json::parse(created.body);
    CHECK(stage.at("eligible").get<bool>());
    CHECK(stage.at("collaboration_root")=="/World");
    CHECK(stage.at("meters_per_unit")==1.0);
    CHECK(stage.at("up_axis")=="Y");
    const auto listed=fixture.controller->GetStages(crow::request{},fixture.owner);
    REQUIRE(listed.code==200);
    CHECK(json::parse(listed.body).at("stages").at(0).at("meters_per_unit")==1.0);
    const auto replay=fixture.CreateStage();
    INFO(replay.body);
    REQUIRE(replay.code==200);
    CHECK(json::parse(replay.body).at("stage_id")==stage.at("stage_id"));
    const auto conflict=fixture.controller->CreateStage(fixture.Request(
        {{"name","Different world"},{"idempotency_key","create-world"}}),fixture.owner);
    CHECK(conflict.code==409);
    idtx::session::StageCatalog recovered(*fixture.locator);
    CHECK(recovered.Find(stage.at("stage_id").get<std::string>()).at("owner")=="alice");
    CHECK(recovered.List("bob","",0,50,false).at("stages").empty());
    auto expired=fixture.owner;
    expired.expires_at=idtx::session::CollaborationContract::Now()-1;
    CHECK(json::parse(fixture.controller->GetStages(crow::request{},expired).body).at("stages").empty());
    FileServingController files(fixture.locator);
    const auto file=stage.at("usd_file").get<std::string>();
    CHECK(files.ServeFile(file,"alice").code==200);
    CHECK(files.ServeFile(file,"bob").code==403);
    CHECK(files.FileExists(file,"bob").code==403);
    CHECK(files.GetFileList(crow::request{},"bob").body.find(file)==std::string::npos);
    auto legacy=fixture.controller->CreateSession(fixture.Request({{"usd_file",file}}),fixture.owner);
    CHECK(legacy.code==409);
    std::ofstream(fixture.directory/"uploads/tunnel.usda")
        << "#usda 1.0\ndef Xform \"Tunnel\" (prepend references = @./" << file << "@) {}\n";
    const auto tunnel=fixture.controller->CreateSession(fixture.Request({{"usd_file","tunnel.usda"}}),fixture.owner);
    CHECK(tunnel.code==409);
}

TEST_CASE("embedded REST enforces explicit mode stage ACLs and membership negotiation")
{
    Fixture fixture;
    const auto protocol=fixture.controller->GetProtocol(crow::request{},fixture.owner);
    REQUIRE(protocol.code==200);
    CHECK(json::parse(protocol.body).at("creation_initial_values").at("fields")==
          json::array({"local_transform","attributes"}));
    auto created=fixture.CreateStage();
    REQUIRE(created.code==201);
    const auto stage=json::parse(created.body);
    auto create=fixture.Request({{"stage_id",stage.at("stage_id")},{"profile","embedded-v1"},
                                 {"mode","collaborative_edit"}});
    CHECK(fixture.controller->CreateSession(create,fixture.other).code==403);
    const auto result=fixture.controller->CreateSession(create,fixture.owner);
    INFO(result.body);
    REQUIRE(result.code==201);
    const auto session=json::parse(result.body);
    const auto id=session.at("session_id").get<std::string>();
    CHECK(session.at("mode")=="collaborative_edit");
    CHECK(session.at("stage_id")==stage.at("stage_id"));
    CHECK(fixture.controller->GetSession(id,fixture.other).code==403);
    CHECK(fixture.controller->DeleteSession(id,fixture.other).code==403);
    CHECK(fixture.controller->CommitSession(id,crow::request{},fixture.other).code==403);
    CHECK(fixture.controller->CommitSession(id,crow::request{},fixture.owner).code==428);
    auto join=fixture.Request({{"profile","embedded-v1"},{"mode","collaborative_runtime"}});
    auto rejected=fixture.controller->JoinSession(id,join,fixture.owner);
    CHECK(rejected.code==409);
    CHECK(json::parse(rejected.body).at("error")=="mode_mismatch");
    join=fixture.Request({{"profile","embedded-v1"},{"mode","collaborative_edit"}});
    auto admitted=fixture.controller->JoinSession(id,join,fixture.owner);
    REQUIRE(admitted.code==201);
    const auto member=json::parse(admitted.body);
    CHECK(member.at("role")=="observer");
    CHECK(member.at("principal")=="alice");
    CHECK(fixture.controller->RevokeMembership(id,member.at("membership_id"),fixture.other).code==403);
    CHECK(fixture.controller->RevokeMembership(id,member.at("membership_id"),fixture.owner).code==204);
}

TEST_CASE("managed stage ACLs cannot be widened when opening a session")
{
    Fixture fixture;
    auto created=fixture.controller->CreateStage(fixture.Request({{"name","Read only world"},
        {"idempotency_key","reader-world"},{"acl",{{"bob",{{"read",true}}}}}}),fixture.owner);
    REQUIRE(created.code==201);
    const auto stage=json::parse(created.body);
    auto request=fixture.Request({{"stage_id",stage.at("stage_id")},{"profile","embedded-v1"},
        {"mode","collaborative_edit"}});
    const auto result=fixture.controller->CreateSession(request,fixture.other);
    INFO(result.body);
    REQUIRE(result.code==201);
    const auto session=json::parse(result.body);
    CHECK_FALSE(session.at("permissions").at("edit").get<bool>());
    CHECK_FALSE(session.at("permissions").at("manage").get<bool>());
    auto altered=json::parse(request.body);
    altered["acl"]={{"bob",{{"read",true},{"edit",true}}}};
    CHECK(fixture.controller->CreateSession(fixture.Request(altered),fixture.other).code==403);
}

TEST_CASE("session HTTP rejects invalid mode tokens and embedded auth bypass")
{
    idtx::tests::TestServer server(idtx::tests::TestServer::WithoutThumbnails());
    server.WaitReady();
    idtx::tests::HttpTestClient http;
    const auto invalid=http.PostJson(server.base_http_url()+"/api/v1/sessions",
        json{{"usd_file","cube.usda"},{"mode","unknown-mode"}}.dump());
    CHECK(invalid.status==400);
    CHECK(http.Get(server.base_http_url()+"/api/v1/sessions?mode=unknown-mode").status==400);
    const auto stage=http.PostJson(server.base_http_url()+"/api/v1/stages",
        json{{"name","No principal"},{"idempotency_key","unauthenticated"}}.dump());
    CHECK(stage.status==401);
}

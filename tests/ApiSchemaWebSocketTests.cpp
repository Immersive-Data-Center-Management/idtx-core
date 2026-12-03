// End-to-end API-schema authoring, convergence, snapshots and persistence.
#include "thirdparty/doctest/doctest.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/listOp.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/tokens.h>

#include "session/SessionManager.h"
#include "support/HttpTestClient.h"
#include "support/ProtoHelpers.h"
#include "support/TestServer.h"
#include "support/WsTestClient.h"

using idtx::tests::HttpTestClient;
using idtx::tests::TestServer;
using idtx::tests::WsTestClient;
using idtx::tests::MakeApiSchemaListOperation;
using idtx::tests::BuildSetPrimApiSchemasRequest;
using namespace idtxcore;

namespace
{
constexpr const char* kPrim = "/Root/Cube";

std::string CreateSession(const TestServer& server)
{
    const auto response = HttpTestClient().PostJson(server.base_http_url() + "/api/v1/sessions",
        nlohmann::json{{"usd_file", "cube.usda"}, {"mode", "collaborative_edit"}}.dump());
    REQUIRE(response.status == 201);
    return nlohmann::json::parse(response.text).at("session_id").get<std::string>();
}

// Retain EVERY frame, so assertions catch spurious transforms, broadcasts on
// failures and duplicate acks rather than silently discarding them.
std::vector<BaseMessage> ReadUntil(WsTestClient& ws, BaseMessage::MessageCase type,
                                 std::uint64_t request_id = 0)
{
    std::vector<BaseMessage> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (std::chrono::steady_clock::now() < deadline)
    {
        const auto bytes = ws.ReadBinary(std::chrono::milliseconds{2000});
        REQUIRE(bytes.has_value());
        BaseMessage msg;
        REQUIRE(msg.ParseFromString(*bytes));
        frames.push_back(std::move(msg));
        if (frames.back().message_case() == type && frames.back().request_id() == request_id)
            return frames;
    }
    FAIL("Expected terminal websocket frame did not arrive");
    return frames;
}

std::vector<BaseMessage> Join(WsTestClient& ws, const TestServer& server, const std::string& sid)
{
    REQUIRE(ws.Connect("127.0.0.1", server.port(), "/ws?sid=" + sid).handshake_ok);
    return ReadUntil(ws, BaseMessage::kSnapshotComplete);
}

std::vector<BaseMessage> RequestSnapshot(WsTestClient& ws, const std::string& sid, std::uint64_t id)
{
    BaseMessage request;
    request.set_session_id(sid);
    request.set_request_id(id);
    request.mutable_snapshot_request();
    ws.SendBinary(request.SerializeAsString());
    return ReadUntil(ws, BaseMessage::kSnapshotComplete, id);
}

struct Pause
{
    std::shared_ptr<idtx::session::SessionCommandScheduler> commands;
    explicit Pause(const std::shared_ptr<idtx::session::Session>& session) : commands(session->commands)
    { commands->Pause(); }
    ~Pause() { commands->Resume(); }
};

pxr::SdfTokenListOp LayerList(const pxr::SdfLayerHandle& layer, const char* path = kPrim)
{
    const auto spec = layer->GetPrimAtPath(pxr::SdfPath(path));
    REQUIRE(spec);
    const auto value = spec->GetInfo(pxr::UsdTokens->apiSchemas);
    REQUIRE(value.IsHolding<pxr::SdfTokenListOp>());
    return value.Get<pxr::SdfTokenListOp>();
}

// A minimal USD client: interpret the public bucket protocol directly, not
// through the server's validator/dispatcher (snapshots can name unknown APIs).
void Replay(const SetPrimApiSchemasBroadcast& frame, const pxr::UsdStageRefPtr& client)
{
    pxr::SdfTokenListOp list;
    const auto spec = client->GetSessionLayer()->GetPrimAtPath(pxr::SdfPath(frame.prim_path()));
    if (!frame.replace() && spec && spec->HasInfo(pxr::UsdTokens->apiSchemas))
        list = spec->GetInfo(pxr::UsdTokens->apiSchemas).Get<pxr::SdfTokenListOp>();
    for (const auto& op : frame.operations())
    {
        pxr::TfTokenVector names;
        for (const auto& name : op.schemas()) names.emplace_back(name);
        switch (op.type())
        {
            case API_SCHEMA_LIST_OP_EXPLICIT:  list.SetExplicitItems(names); break;
            case API_SCHEMA_LIST_OP_ADDED:     list.SetAddedItems(names); break;
            case API_SCHEMA_LIST_OP_PREPENDED: list.SetPrependedItems(names); break;
            case API_SCHEMA_LIST_OP_APPENDED:  list.SetAppendedItems(names); break;
            case API_SCHEMA_LIST_OP_DELETED:   list.SetDeletedItems(names); break;
            case API_SCHEMA_LIST_OP_ORDERED:   list.SetOrderedItems(names); break;
            default: FAIL("Server broadcast an invalid list operation");
        }
    }
    REQUIRE(client->GetPrimAtPath(pxr::SdfPath(frame.prim_path())).SetMetadata(pxr::UsdTokens->apiSchemas, list));
}

pxr::UsdStageRefPtr ClientStage(const TestServer& server)
{
    auto stage = pxr::UsdStage::Open(pxr::SdfLayer::OpenAsAnonymous((server.uploads_root() / "cube.usda").string()));
    REQUIRE(stage);
    stage->SetEditTarget(pxr::UsdEditTarget(stage->GetSessionLayer()));
    return stage;
}
} // namespace

TEST_CASE("api schemas ws: partial success echoes only authored operations to every client before ack")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient a, b;
    const auto base = Join(a, server, sid).back().server_seq();
    Join(b, server, sid);
    a.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED,
                                  {"PhysicsRigidBodyAPI", "UnknownAPI", "CollectionAPI:parts"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED, {"MaterialBindingAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ADDED, {"PrimvarsAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_DELETED, {"MotionAPI"})}, 41));
    const auto origin = ReadUntil(a, BaseMessage::kSetPrimApiSchemasAck, 41);
    REQUIRE(origin.size() == 2);
    REQUIRE(origin[0].has_set_prim_api_schemas_broadcast());
    CHECK(origin[0].session_id() == sid);
    CHECK(origin[0].server_seq() == base + 1);
    CHECK(origin[1].server_seq() == origin[0].server_seq());
    const auto& broadcast = origin[0].set_prim_api_schemas_broadcast();
    CHECK(broadcast.prim_path() == kPrim);
    CHECK_FALSE(broadcast.replace());
    REQUIRE(broadcast.operations_size() == 3);
    CHECK(broadcast.operations(0).schemas_size() == 2);
    CHECK(broadcast.operations(0).schemas(0) == "PhysicsRigidBodyAPI");
    CHECK(broadcast.operations(0).schemas(1) == "CollectionAPI:parts");
    CHECK(broadcast.operations(1).type() == API_SCHEMA_LIST_OP_APPENDED);
    CHECK(broadcast.operations(2).type() == API_SCHEMA_LIST_OP_DELETED);
    const auto& ack = origin[1].set_prim_api_schemas_ack();
    REQUIRE(ack.failed_size() == 2);
    CHECK(ack.failed(0).name() == "UnknownAPI");
    CHECK(ack.failed(0).reason() == API_SCHEMA_FAILURE_UNKNOWN_SCHEMA);
    CHECK(ack.failed(0).operation_index() == 0);
    CHECK(ack.failed(0).schema_index() == 1);
    CHECK_FALSE(ack.failed(0).detail().empty());
    CHECK(ack.failed(1).operation_index() == 2);
    CHECK(ack.failed(1).reason() == API_SCHEMA_FAILURE_NOT_APPLIED_SCHEMA);

    // An empty request is a deterministic queue barrier on the peer. It also
    // proves the peer receives only the echo, not the initiator's failure Ack.
    b.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {}, 42));
    const auto peer = ReadUntil(b, BaseMessage::kSetPrimApiSchemasAck, 42);
    REQUIRE(peer.size() == 2);
    CHECK(peer[0].SerializeAsString() == origin[0].SerializeAsString());

    const auto client = ClientStage(server);
    Replay(broadcast, client);
    const auto session = server.session_manager().Get(sid);
    Pause paused(session);
    CHECK(LayerList(client->GetSessionLayer()) == LayerList(session->stage->GetSessionLayer()));
    CHECK(client->GetPrimAtPath(pxr::SdfPath(kPrim)).GetAppliedSchemas() ==
          session->stage->GetPrimAtPath(pxr::SdfPath(kPrim)).GetAppliedSchemas());
}

TEST_CASE("api schemas ws: all-failed batches do not broadcast, dirty the layer or advance the sequence")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient a, b;
    const auto seq = Join(a, server, sid).back().server_seq();
    Join(b, server, sid);
    a.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {"UnknownAPI", "CollectionAPI"})}, 51));
    const auto frames = ReadUntil(a, BaseMessage::kSetPrimApiSchemasAck, 51);
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].server_seq() == seq);
    CHECK(frames[0].set_prim_api_schemas_ack().failed_size() == 2);
    b.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {}, 52));
    CHECK(ReadUntil(b, BaseMessage::kSetPrimApiSchemasAck, 52).size() == 1);
    const auto session = server.session_manager().Get(sid);
    Pause paused(session);
    CHECK(session->stage->GetSessionLayer()->IsEmpty());
    CHECK_FALSE(session->dirty.load());
}

TEST_CASE("api schemas ws: joins and requested snapshots replay exact list edits before schema attributes")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient author;
    Join(author, server, sid);
    author.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"GeomModelAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ADDED, {"MotionAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED, {"MaterialBindingAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_DELETED, {"CollectionAPI:old"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ORDERED, {"MaterialBindingAPI", "MotionAPI", "GeomModelAPI"})}, 61));
    REQUIRE(ReadUntil(author, BaseMessage::kSetPrimApiSchemasAck, 61).back().set_prim_api_schemas_ack().failed().empty());
    author.SendBinary(BuildSetPrimApiSchemasRequest(sid, "/Root", {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {})}, 62));
    const auto cleared = ReadUntil(author, BaseMessage::kSetPrimApiSchemasAck, 62);
    REQUIRE(cleared.size() == 2);
    REQUIRE(cleared[0].set_prim_api_schemas_broadcast().operations_size() == 1);
    CHECK(cleared[0].set_prim_api_schemas_broadcast().operations(0).schemas().empty());

    author.SendBinary(idtx::tests::BuildSetPrimAttributesRequest(sid, kPrim,
        {idtx::tests::MakeStringAttr("model:drawMode", "token", {"bounds"})}, 63));
    const auto attributes = ReadUntil(author, BaseMessage::kSetPrimAttributesAck, 63);
    REQUIRE(attributes.back().set_prim_attributes_ack().failed().empty());
    const auto seq = attributes.back().server_seq();

    WsTestClient late;
    const auto joined = Join(late, server, sid);
    const auto requested = RequestSnapshot(author, sid, 64);
    for (const auto* frames : {&joined, &requested})
    {
        auto client = ClientStage(server);
        // A resnapshot must replace old/optimistic buckets, not merge them.
        pxr::SdfTokenListOp optimistic;
        optimistic.SetPrependedItems({pxr::TfToken("CollectionAPI:optimistic")});
        REQUIRE(client->GetPrimAtPath(pxr::SdfPath(kPrim)).SetMetadata(pxr::UsdTokens->apiSchemas, optimistic));
        int schema_frames = 0;
        bool cube_schemas_seen = false;
        bool attributes_seen = false;
        for (const auto& frame : *frames)
        {
            if (frame.has_handshake()) continue;
            CHECK(frame.server_seq() == seq);
            if (frame.has_set_prim_api_schemas_broadcast())
            {
                const auto& broadcast = frame.set_prim_api_schemas_broadcast();
                CHECK(broadcast.replace());
                if (broadcast.prim_path() == kPrim)
                {
                    CHECK(broadcast.operations_size() == 5);
                    cube_schemas_seen = true;
                }
                else
                {
                    CHECK(broadcast.prim_path() == "/Root");
                    REQUIRE(broadcast.operations_size() == 1);
                    CHECK(broadcast.operations(0).type() == API_SCHEMA_LIST_OP_EXPLICIT);
                    CHECK(broadcast.operations(0).schemas().empty());
                }
                Replay(broadcast, client);
                ++schema_frames;
            }
            if (frame.has_set_prim_attributes_broadcast())
            {
                CHECK(cube_schemas_seen);
                attributes_seen = true;
            }
        }
        CHECK(schema_frames == 2);
        CHECK(attributes_seen);
        const auto session = server.session_manager().Get(sid);
        Pause paused(session);
        CHECK(LayerList(client->GetSessionLayer()) == LayerList(session->stage->GetSessionLayer()));
        CHECK(LayerList(client->GetSessionLayer(), "/Root").IsExplicit());
        CHECK(client->GetPrimAtPath(pxr::SdfPath(kPrim)).GetAppliedSchemas() ==
              session->stage->GetPrimAtPath(pxr::SdfPath(kPrim)).GetAppliedSchemas());
    }
}

TEST_CASE("api schemas ws: created then deleted prims retain schema opinions in snapshots")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient author;
    Join(author, server, sid);
    author.SendBinary(idtx::tests::BuildCreatePrimRequest(sid, "/Root", PRIM_TYPE_XFORM, 71));
    const auto created = ReadUntil(author, BaseMessage::kAck, 71);
    REQUIRE(created.front().has_create_prim_broadcast());
    const auto parent = "/Root/" + created.front().create_prim_broadcast().prim_name();
    author.SendBinary(idtx::tests::BuildCreatePrimRequest(sid, parent, PRIM_TYPE_XFORM, 72));
    const auto child_created = ReadUntil(author, BaseMessage::kAck, 72);
    const auto child = parent + "/" + child_created.front().create_prim_broadcast().prim_name();
    author.SendBinary(BuildSetPrimApiSchemasRequest(sid, child, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"CollectionAPI:parts"})}, 73));
    REQUIRE(ReadUntil(author, BaseMessage::kSetPrimApiSchemasAck, 73).back().set_prim_api_schemas_ack().failed().empty());
    author.SendBinary(idtx::tests::BuildSetPrimActiveRequest(sid, parent, false, 74));
    REQUIRE(ReadUntil(author, BaseMessage::kAck, 74).back().ack().ok());

    WsTestClient late;
    const auto frames = Join(late, server, sid);
    int creations = 0;
    bool schemas_seen = false;
    bool deletion_seen = false;
    for (const auto& frame : frames)
    {
        if (frame.has_create_prim_broadcast()) ++creations;
        if (frame.has_set_prim_api_schemas_broadcast())
        {
            CHECK(creations == 2);
            CHECK_FALSE(deletion_seen);
            CHECK(frame.set_prim_api_schemas_broadcast().prim_path() == child);
            CHECK(frame.set_prim_api_schemas_broadcast().operations(0).schemas(0) == "CollectionAPI:parts");
            schemas_seen = true;
        }
        if (frame.has_set_prim_active_broadcast())
        {
            CHECK(schemas_seen);
            CHECK_FALSE(frame.set_prim_active_broadcast().active());
            deletion_seen = true;
        }
    }
    CHECK(schemas_seen);
    CHECK(deletion_seen);
}

TEST_CASE("api schemas ws: schema edits do not stale a peer's in-flight transform")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient a, b;
    Join(a, server, sid);
    const auto base = Join(b, server, sid).back().server_seq();
    a.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"MotionAPI"})}, 81));
    const auto authored = ReadUntil(a, BaseMessage::kSetPrimApiSchemasAck, 81);
    REQUIRE(authored.size() == 2);
    b.SendBinary(idtx::tests::BuildTransformUpdate(sid, "cube.usda", kPrim, 1, 2, 3, 82, base));
    const auto peer = ReadUntil(b, BaseMessage::kAck, 82);
    REQUIRE(peer.size() == 2); // schema echo, then transform Ack
    CHECK(peer.back().ack().ok());
    CHECK(peer.back().server_seq() == authored.back().server_seq() + 1);
}

TEST_CASE("api schemas ws: admission budgets report per-entry errors and leave the stage untouched")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient ws;
    Join(ws, server, sid);
    std::vector<ApiSchemaListOperation> operations;
    bool empty_arrays = false;
    SUBCASE("schema count")
    {
        auto op = MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {});
        for (int i = 0; i < 1025; ++i) op.add_schemas("CollectionAPI:part_" + std::to_string(i));
        operations.push_back(std::move(op));
    }
    SUBCASE("operation count, including empty arrays")
    {
        operations.resize(1025, MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {}));
        empty_arrays = true;
    }
    ws.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, operations, 91));
    const auto frames = ReadUntil(ws, BaseMessage::kSetPrimApiSchemasAck, 91);
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].server_seq() == 0);
    const auto& ack = frames[0].set_prim_api_schemas_ack();
    REQUIRE(ack.failed_size() == 1025);
    for (int i = 0; i < ack.failed_size(); ++i)
    {
        CHECK(ack.failed(i).reason() == API_SCHEMA_FAILURE_REQUEST_TOO_LARGE);
        CHECK(ack.failed(i).has_schema_index() == !empty_arrays);
        CHECK(ack.failed(i).operation_index() == (empty_arrays ? i : 0));
    }
    const auto session = server.session_manager().Get(sid);
    Pause paused(session);
    CHECK(session->stage->GetSessionLayer()->IsEmpty());

    // The byte budget is also checked before copying/queuing, even with only
    // one schema. Exercise admission directly to avoid an 8 MiB wire fixture.
    SetPrimApiSchemasRequest oversized;
    oversized.set_prim_path(kPrim);
    auto* op = oversized.add_operations();
    op->set_type(API_SCHEMA_LIST_OP_PREPENDED);
    op->add_schemas(std::string(8u * 1024 * 1024, 'a'));
    CHECK(server.session_manager().SubmitSetPrimApiSchemasCommand(sid, oversized, 0, 92) ==
          idtx::session::SessionManager::SubmitStatus::RequestTooLarge);
}

TEST_CASE("api schemas ws: queue-full and closing rejections use the schema Ack for every entry")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient ws;
    Join(ws, server, sid);
    const auto session = server.session_manager().Get(sid);
    Pause paused(session);
    ApiSchemaFailureReason reason = API_SCHEMA_FAILURE_UNSPECIFIED;
    SUBCASE("queue full")
    {
        for (std::size_t i = 0; i < idtx::session::SessionCommandScheduler::kMailboxCapacity; ++i)
            REQUIRE(session->commands->TrySubmit(idtx::session::FlushCommand{}) ==
                    idtx::session::CommandAdmissionStatus::Accepted);
        reason = API_SCHEMA_FAILURE_QUEUE_FULL;
    }
    SUBCASE("session closing")
    {
        session->commands->CloseAdmission();
        reason = API_SCHEMA_FAILURE_SESSION_CLOSING;
    }
    ws.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"MotionAPI", "GeomModelAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {})}, 101));
    const auto frames = ReadUntil(ws, BaseMessage::kSetPrimApiSchemasAck, 101);
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].server_seq() == 0);
    const auto& ack = frames[0].set_prim_api_schemas_ack();
    REQUIRE(ack.failed_size() == 3);
    for (const auto& error : ack.failed()) CHECK(error.reason() == reason);
    CHECK_FALSE(ack.failed(2).has_schema_index());
    CHECK(ack.failed(2).operation_index() == 1);
    CHECK(session->stage->GetSessionLayer()->IsEmpty());
}

TEST_CASE("api schemas ws: empty operations on missing prims fail and forged server frames are ignored")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    const auto sid = CreateSession(server);
    WsTestClient ws;
    Join(ws, server, sid);
    BaseMessage forged;
    auto* broadcast = forged.mutable_set_prim_api_schemas_broadcast();
    broadcast->set_prim_path(kPrim);
    *broadcast->add_operations() = MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"MotionAPI"});
    ws.SendBinary(forged.SerializeAsString());
    forged.mutable_set_prim_api_schemas_ack()->set_prim_path(kPrim);
    ws.SendBinary(forged.SerializeAsString());
    ws.SendBinary(BuildSetPrimApiSchemasRequest(sid, "/Missing", {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {})}, 111));
    const auto frames = ReadUntil(ws, BaseMessage::kSetPrimApiSchemasAck, 111);
    REQUIRE(frames.size() == 1);
    REQUIRE(frames[0].set_prim_api_schemas_ack().failed_size() == 1);
    const auto& error = frames[0].set_prim_api_schemas_ack().failed(0);
    CHECK(error.reason() == API_SCHEMA_FAILURE_PRIM_NOT_FOUND);
    CHECK_FALSE(error.has_schema_index());
    CHECK(frames[0].server_seq() == 0);
    const auto session = server.session_manager().Get(sid);
    Pause paused(session);
    CHECK(session->stage->GetSessionLayer()->IsEmpty());
}

TEST_CASE("api schemas ws: schema-only changes flush to the sidecar and commit to the USD file")
{
    TestServer server(TestServer::WithoutThumbnails());
    server.WaitReady();
    bool root_opinion = false;
    SUBCASE("only the session authors schemas") {}
    SUBCASE("legacy edits compose over a non-explicit root opinion")
    {
        const auto root = pxr::UsdStage::Open((server.uploads_root() / "cube.usda").string());
        pxr::SdfTokenListOp schemas;
        schemas.SetPrependedItems({pxr::TfToken("CollectionAPI:root")});
        REQUIRE(root->GetPrimAtPath(pxr::SdfPath(kPrim)).SetMetadata(pxr::UsdTokens->apiSchemas, schemas));
        REQUIRE(root->GetRootLayer()->Save());
        root_opinion = true;
    }
    SUBCASE("legacy edits compose over an explicit root opinion")
    {
        const auto root = pxr::UsdStage::Open((server.uploads_root() / "cube.usda").string());
        REQUIRE(root->GetPrimAtPath(pxr::SdfPath(kPrim)).SetMetadata(pxr::UsdTokens->apiSchemas,
            pxr::SdfTokenListOp::CreateExplicit({pxr::TfToken("CollectionAPI:root")})));
        REQUIRE(root->GetRootLayer()->Save());
        root_opinion = true;
    }
    const auto sid = CreateSession(server);
    WsTestClient ws;
    Join(ws, server, sid);
    ws.SendBinary(BuildSetPrimApiSchemasRequest(sid, kPrim, {
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"GeomModelAPI", "CollectionAPI:parts"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ADDED, {"MotionAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED, {"MaterialBindingAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_DELETED, {"CollectionAPI:old"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ORDERED,
            {"MaterialBindingAPI", "GeomModelAPI", "MotionAPI", "CollectionAPI:parts"})}, 121));
    const auto frames = ReadUntil(ws, BaseMessage::kSetPrimApiSchemasAck, 121);
    REQUIRE(frames.back().set_prim_api_schemas_ack().failed().empty());
    const auto session = server.session_manager().Get(sid);
    pxr::SdfTokenListOp authored;
    pxr::TfTokenVector applied;
    {
        Pause paused(session);
        authored = LayerList(session->stage->GetSessionLayer());
        applied = session->stage->GetPrimAtPath(pxr::SdfPath(kPrim)).GetAppliedSchemas();
    }
    server.session_manager().SubmitFlushDirtySessionsCommand();
    session->commands->WaitIdle();
    const auto saved = pxr::SdfLayer::OpenAsAnonymous(session->sidecar_path.string());
    REQUIRE(saved);
    CHECK(LayerList(saved) == authored);

    const auto commit = HttpTestClient().PostJson(
        server.base_http_url() + "/api/v1/sessions/" + sid + "/commit", "{}");
    REQUIRE(commit.status == 200);
    const auto disk = ClientStage(server);
    CHECK(disk->GetPrimAtPath(pxr::SdfPath(kPrim)).GetAppliedSchemas() == applied);
    if (!root_opinion) CHECK(LayerList(disk->GetRootLayer()) == authored);
}

// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#include <doctest/doctest.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>
#include <idtx/proto/base.pb.h>
#include "controller/WebSocketController.h"
#include "session/SessionManager.h"
#include "utils/Uuid.h"

namespace
{
using Json = nlohmann::json;
using Contract = idtx::session::CollaborationContract;
using Mode = idtx::dto::SessionMode;

struct RecordedConnection : crow::websocket::connection
{
    RecordedConnection() { userdata(nullptr); }
    std::mutex mutex;
    std::vector<std::string> text;
    std::vector<std::string> binary;
    std::string closed;
    void send_binary(std::string data) override { std::lock_guard lock(mutex); binary.push_back(std::move(data)); }
    void send_text(std::string data) override { std::lock_guard lock(mutex); text.push_back(std::move(data)); }
    void send_ping(std::string) override {}
    void send_pong(std::string) override {}
    void close(const std::string& reason, std::uint16_t) override { std::lock_guard lock(mutex); closed = reason; }
    std::string get_remote_ip() override { return "127.0.0.1"; }
    std::string get_subprotocol() const override { return {}; }
    Json LastText() { std::lock_guard lock(mutex); return Json::parse(text.back()); }
    bool IsClosed() { std::lock_guard lock(mutex); return !closed.empty(); }
};

struct SocketFixture
{
    std::filesystem::path root = std::filesystem::temp_directory_path() / ("idtx-ws-contract-" + idtx::utils::GenerateUuidV4());
    std::shared_ptr<idtx::session::SessionManager> manager;
    std::shared_ptr<idtx::session::Session> session;
    std::unique_ptr<WebSocketController> controller;
    explicit SocketFixture(Mode mode)
    {
        std::filesystem::create_directories(root / "uploads");
        { std::ofstream file(root / "uploads" / "world.usda");
          file << "#usda 1.0\n(defaultPrim = \"World\"\nmetersPerUnit = 1\nupAxis = \"Y\")\ndef Xform \"World\" { }\n"; }
        manager = std::make_shared<idtx::session::SessionManager>(
            idtx::utils::UsdFileLocator((root / "uploads").string(), (root / "sessions").string()));
        std::string error; idtx::session::SessionManager::CreateStatus status;
        session = manager->Create("world.usda", mode, error, status);
        REQUIRE(session);
        session->collaboration = Contract::FromMetadata({{"profile", "embedded-v1"},
            {"owner", "alice"}, {"mode", mode}, {"protected_root", "/World"}});
        controller = std::make_unique<WebSocketController>(manager);
    }
    ~SocketFixture()
    {
        controller.reset(); session.reset(); manager.reset();
        std::error_code ec; std::filesystem::remove_all(root, ec);
    }
    Contract::Membership Join(const std::string& role = "observer")
    {
        std::string error;
        const auto features = role == "participant" ? std::set<std::string>{"runtime_presence_v1"} : std::set<std::string>{};
        auto member = session->collaboration->Join("alice", Contract::Now() + 600, session->mode, features, role, error);
        REQUIRE(member); return *member;
    }
    crow::request Request(const std::string& member, const std::string& mode)
    {
        crow::request request;
        request.raw_url = "/ws?sid=" + session->id + "&membership_id=" + member + "&mode=" + mode;
        request.url_params = crow::query_string(request.raw_url);
        return request;
    }
};
}

TEST_CASE("Embedded socket admission binds the admitted principal and actual mode")
{
    SocketFixture fixture(Mode::CollaborativeEdit);
    const auto member = fixture.Join();
    void* data = nullptr;
    auto request = fixture.Request(member.id, "collaborative_edit");
    CHECK_FALSE(fixture.controller->OnAccept(request, &data));
    CHECK_FALSE(fixture.controller->OnAccept(request, &data, "bob", Contract::Now() + 600, true));
    CHECK_FALSE(fixture.controller->OnAccept(request, &data, "alice", Contract::Now() - 1, true));
    auto wrong_mode = fixture.Request(member.id, "collaborative_runtime");
    CHECK_FALSE(fixture.controller->OnAccept(wrong_mode, &data, "alice", Contract::Now() + 600, true));
    REQUIRE(fixture.controller->OnAccept(request, &data, "alice", Contract::Now() + 600, true));
    RecordedConnection connection; connection.userdata(data);
    fixture.controller->OnOpen(connection);
    fixture.controller->OnMessage(connection, R"({"type":"presence.activate"})", false);
    CHECK(connection.LastText()["error"] == "mode_mismatch");
    CHECK(fixture.session->server_seq.load() == 0);
    fixture.session->collaboration->Revoke(member.id);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!connection.IsClosed() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(connection.IsClosed()); // revocation is detected even while the socket is idle
    fixture.controller->OnMessage(connection, R"({"type":"presence.roster"})", false);
    CHECK(connection.IsClosed());
    fixture.controller->OnClose(connection, "test", 1000);
}

TEST_CASE("Runtime pose traffic is transient and does not touch scene sequence or dirty state")
{
    SocketFixture fixture(Mode::CollaborativeRuntime);
    const auto member = fixture.Join("participant");
    void* data = nullptr;
    auto request = fixture.Request(member.id, "collaborative_runtime");
    REQUIRE(fixture.controller->OnAccept(request, &data, "alice", Contract::Now() + 600, true));
    RecordedConnection connection; connection.userdata(data);
    fixture.controller->OnOpen(connection);
    Json handshake;
    { std::lock_guard lock(connection.mutex); handshake = Json::parse(connection.text.front()); }
    const auto incarnation = handshake["presence"]["incarnation"];
    fixture.controller->OnMessage(connection, Json({{"type", "presence.activate"},
        {"incarnation", incarnation}, {"generation", 1}}).dump(), false);
    fixture.controller->OnMessage(connection, Json({{"type", "presence.pose"},
        {"incarnation", incarnation}, {"generation", 1}, {"sequence", 1},
        {"frame", "collaboration_root"}, {"nodes", {{"head", {{"position", {0, 1.7, 0}},
            {"rotation", {0, 0, 0, 1}}}}}}}).dump(), false);
    CHECK(connection.LastText()["type"] == "presence.pose");
    CHECK(fixture.session->server_seq.load() == 0);
    CHECK_FALSE(fixture.session->dirty.load());
    fixture.controller->OnClose(connection, "test", 1000);
    CHECK(fixture.session->clients.empty());
}

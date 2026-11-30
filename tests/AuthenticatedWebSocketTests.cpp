// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#include <doctest/doctest.h>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <crow.h>
#include <cpr/cpr.h>
#include <jwt-cpp/jwt.h>
#include <nlohmann/json.hpp>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include "session/SessionManager.h"
#include "support/ProtoHelpers.h"
#include "support/TestServer.h"
#include "support/WsTestClient.h"

namespace
{
using Json = nlohmann::json;
using namespace std::chrono_literals;
using idtx::tests::TestServer;
using idtx::tests::WsTestClient;

struct SigningKey
{
    std::string private_pem;
    std::string public_pem;
    Json jwk;
    SigningKey()
    {
        std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
            EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
        if (!context || EVP_PKEY_keygen_init(context.get()) != 1
            || EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), 2048) != 1)
            throw std::runtime_error("Cannot initialize test signing key");
        EVP_PKEY* generated = nullptr;
        if (EVP_PKEY_keygen(context.get(), &generated) != 1)
            throw std::runtime_error("Cannot generate test signing key");
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(generated, EVP_PKEY_free);
        std::unique_ptr<BIO, decltype(&BIO_free)> private_bio(BIO_new(BIO_s_mem()), BIO_free);
        std::unique_ptr<BIO, decltype(&BIO_free)> public_bio(BIO_new(BIO_s_mem()), BIO_free);
        if (!private_bio || !public_bio
            || PEM_write_bio_PrivateKey(private_bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1
            || PEM_write_bio_PUBKEY(public_bio.get(), key.get()) != 1)
            throw std::runtime_error("Cannot serialize test signing key");
        char* buffer = nullptr;
        const auto private_size = BIO_get_mem_data(private_bio.get(), &buffer);
        private_pem.assign(buffer, static_cast<std::size_t>(private_size));
        const auto public_size = BIO_get_mem_data(public_bio.get(), &buffer);
        public_pem.assign(buffer, static_cast<std::size_t>(public_size));
        const auto component = [&](const char* name) {
            BIGNUM* number = nullptr;
            if (EVP_PKEY_get_bn_param(key.get(), name, &number) != 1)
                throw std::runtime_error("Cannot export test JWK component");
            std::unique_ptr<BIGNUM, decltype(&BN_free)> owned(number, BN_free);
            std::string bytes(static_cast<std::size_t>(BN_num_bytes(number)), '\0');
            BN_bn2bin(number, reinterpret_cast<unsigned char*>(bytes.data()));
            return jwt::base::trim<jwt::alphabet::base64url>(
                jwt::base::encode<jwt::alphabet::base64url>(bytes));
        };
        jwk = {{"kty", "RSA"}, {"kid", "test-signing-key"}, {"use", "sig"},
               {"alg", "RS256"}, {"n", component(OSSL_PKEY_PARAM_RSA_N)},
               {"e", component(OSSL_PKEY_PARAM_RSA_E)}};
    }
    std::string Token(const std::string& issuer, const std::string& principal,
                      std::chrono::seconds lifetime = 300s) const
    {
        const auto now = std::chrono::system_clock::now();
        return jwt::create().set_type("JWT").set_key_id("test-signing-key")
            .set_issuer(issuer).set_audience("idtx-auth-tests").set_subject(principal)
            .set_issued_at(now).set_expires_at(now + lifetime)
            .sign(jwt::algorithm::rs256(public_pem, private_pem, "", ""));
    }
};

class LocalOidcProvider
{
public:
    SigningKey key;
    std::string issuer;
    LocalOidcProvider()
    {
        asio::io_context context;
        asio::ip::tcp::acceptor reserve(context, {asio::ip::tcp::v4(), 0});
        const auto port = reserve.local_endpoint().port();
        reserve.close();
        issuer = "http://127.0.0.1:" + std::to_string(port);
        CROW_ROUTE(app_, "/.well-known/openid-configuration")([this] {
            return crow::response(200, Json({{"issuer", issuer},
                {"jwks_uri", issuer + "/jwks"}}).dump());
        });
        CROW_ROUTE(app_, "/jwks")([this] {
            return crow::response(200, Json({{"keys", Json::array({key.jwk})}}).dump());
        });
        worker_ = std::thread([this, port] { app_.bindaddr("127.0.0.1").port(port).concurrency(2).run(); });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const auto response = cpr::Get(cpr::Url{issuer + "/jwks"}, cpr::Timeout{200});
            if (response.status_code == 200) return;
            std::this_thread::sleep_for(10ms);
        }
        app_.stop(); worker_.join();
        throw std::runtime_error("Local OIDC provider did not become ready");
    }
    ~LocalOidcProvider() { app_.stop(); if (worker_.joinable()) worker_.join(); }
private:
    crow::SimpleApp app_;
    std::thread worker_;
};

cpr::Response Post(const std::string& url, const Json& body, const std::string& token)
{
    return cpr::Post(cpr::Url{url}, cpr::Body{body.dump()}, cpr::Timeout{5000},
        cpr::Header{{"Content-Type", "application/json"}, {"Authorization", "Bearer " + token}});
}

bool WaitClosed(WsTestClient& socket)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (socket.is_open() && std::chrono::steady_clock::now() < deadline)
        socket.ReadBinary(4500ms);
    return !socket.is_open();
}
}

TEST_CASE("RS256 authenticated HTTP and websocket upgrades enforce membership ACL and revocation")
{
    LocalOidcProvider oidc;
    auto options = TestServer::WithoutThumbnails();
    options.oidc_wellknown_url = oidc.issuer + "/.well-known/openid-configuration";
    options.oidc_audience = "idtx-auth-tests";
    TestServer server(options);
    server.WaitReady();
    const auto alice = oidc.key.Token(oidc.issuer, "alice");
    const auto bob = oidc.key.Token(oidc.issuer, "bob");
    const auto base = server.base_http_url();
    CHECK(cpr::Get(cpr::Url{base + "/api/v1/sessions"}, cpr::Timeout{5000}).status_code == 401);
    const auto stage_response = Post(base + "/api/v1/stages",
        {{"name", "Authenticated world"}, {"template", "empty"},
         {"idempotency_key", "auth-world"}, {"acl", {{"bob", {{"read", true}}}}}}, alice);
    INFO(stage_response.text);
    REQUIRE(stage_response.status_code == 201);
    const auto stage = Json::parse(stage_response.text);
    const auto created = Post(base + "/api/v1/sessions",
        {{"stage_id", stage["stage_id"]}, {"mode", "collaborative_edit"},
         {"profile", "embedded-v1"}}, alice);
    INFO(created.text);
    REQUIRE(created.status_code == 201);
    const auto session_id = Json::parse(created.text).at("session_id").get<std::string>();
    const auto session_url = base + "/api/v1/sessions/" + session_id;
    const auto join = [&](const std::string& token) {
        const auto response = Post(session_url + "/join",
            {{"profile", "embedded-v1"}, {"mode", "collaborative_edit"}}, token);
        INFO(response.text); REQUIRE(response.status_code == 201);
        return Json::parse(response.text);
    };
    const auto member = join(bob);
    const auto target = member.at("ws_url").get<std::string>();
    CHECK(member.at("principal") == "bob");
    CHECK_FALSE(member.at("permissions").at("edit").get<bool>());
    { WsTestClient socket; CHECK_FALSE(socket.Connect(server.host(), server.port(), target).handshake_ok); }
    { WsTestClient socket; CHECK_FALSE(socket.Connect(server.host(), server.port(), target, "invalid-token").handshake_ok); }
    { WsTestClient socket; CHECK_FALSE(socket.Connect(server.host(), server.port(), target, alice).handshake_ok); }
    { WsTestClient socket; CHECK_FALSE(socket.Connect(server.host(), server.port(), target, oidc.key.Token(oidc.issuer, "bob", -1s)).handshake_ok); }
    {
        SigningKey different_key;
        WsTestClient socket;
        CHECK_FALSE(socket.Connect(server.host(), server.port(), target,
            different_key.Token(oidc.issuer, "bob")).handshake_ok);
    }
    {
        std::string wrong_mode = target;
        wrong_mode.replace(wrong_mode.find("collaborative_edit"), std::string("collaborative_edit").size(), "collaborative_runtime");
        WsTestClient socket; CHECK_FALSE(socket.Connect(server.host(), server.port(), wrong_mode, bob).handshake_ok);
    }
    WsTestClient socket;
    REQUIRE(socket.Connect(server.host(), server.port(), target, bob).handshake_ok);
    const auto snapshot = idtx::tests::WaitForMessage(socket, 3s, [](const auto& message) { return message.has_snapshot_complete(); });
    REQUIRE(snapshot);
    socket.SendBinary(idtx::tests::BuildCreatePrimRequest(session_id, "/World", idtxcore::PRIM_TYPE_CUBE, 1));
    const auto rejected = idtx::tests::WaitForMessage(socket, 3s, [](const auto& message) { return message.has_ack() && message.request_id() == 1; });
    REQUIRE(rejected);
    CHECK_FALSE(rejected->ack().ok());
    CHECK(rejected->ack().error() == "permission_denied");
    const auto session = server.session_manager().Get(session_id);
    REQUIRE(session);
    CHECK(session->server_seq.load() == 0);
    const auto revoked = cpr::Delete(cpr::Url{session_url + "/memberships/" + member.at("membership_id").get<std::string>()},
        cpr::Header{{"Authorization", "Bearer " + alice}}, cpr::Timeout{5000});
    REQUIRE(revoked.status_code == 204);
    CHECK(WaitClosed(socket));
    { WsTestClient retry; CHECK_FALSE(retry.Connect(server.host(), server.port(), target, bob).handshake_ok); }

    // Token expiry also closes a connected, idle member without relying on a
    // client heartbeat or a subsequent scene mutation.
    const auto expiring_token = oidc.key.Token(oidc.issuer, "bob", 3s);
    const auto expiring_member = join(expiring_token);
    WsTestClient expiring_socket;
    REQUIRE(expiring_socket.Connect(server.host(), server.port(), expiring_member.at("ws_url"), expiring_token).handshake_ok);
    CHECK(WaitClosed(expiring_socket));
    CHECK(session->server_seq.load() == 0);

    // Explicit end exercises the asynchronous close path from an HTTP IO
    // callback; it must not deadlock by reentering detach under clients_mutex.
    const auto owner_member = join(alice);
    WsTestClient owner_socket;
    REQUIRE(owner_socket.Connect(server.host(), server.port(), owner_member.at("ws_url"), alice).handshake_ok);
    const auto ended = cpr::Delete(cpr::Url{session_url},
        cpr::Header{{"Authorization", "Bearer " + alice}}, cpr::Timeout{5000});
    REQUIRE(ended.status_code == 204);
    CHECK(WaitClosed(owner_socket));
}

#include "thirdparty/doctest/doctest.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/usd/payloads.h>
#include <pxr/usd/usd/references.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdUtils/usdzPackage.h>

#include "controller/FileServingController.h"
#include "session/StageCatalog.h"
#include "support/HttpTestClient.h"
#include "support/TestServer.h"

using idtx::tests::HttpTestClient;
using idtx::tests::TestServer;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace
{

void WriteAsset(const fs::path& path, const std::string& metadata = {})
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path);
    REQUIRE(output.is_open());
    output << "#usda 1.0\n(\n    defaultPrim = \"Asset\"\n" << metadata
           << "\n)\ndef Xform \"Asset\" {}\n";
}

} // namespace

TEST_CASE("asset listing returns recursive USD metadata and uploads-root paths")
{
    TestServer server{TestServer::WithoutThumbnails()};
    server.WaitReady();
    const fs::path assets = server.uploads_root() / "assets";
    const fs::path chair = assets / "somefolder/chair.usda";
    WriteAsset(chair, "    upAxis = \"Z\"\n    metersPerUnit = 0.001");
    WriteAsset(assets / "default.usda");
    WriteAsset(assets / "y_up.usda", "    upAxis = \"Y\"\n    metersPerUnit = 1");
    fs::create_directories(assets / "nested/deep");
    const auto layer = pxr::SdfLayer::FindOrOpen(chair.generic_string());
    REQUIRE(layer);
    REQUIRE(layer->Export((assets / "table.usd").generic_string()));
    REQUIRE(layer->Export((assets / "nested/deep/box.usdc").generic_string()));
    REQUIRE(pxr::UsdUtilsCreateNewUsdzPackage(pxr::SdfAssetPath(chair.generic_string()),
                                             (assets / "somefolder/office.chair.usdz").generic_string()));

    // Neither files outside assets/ nor non-USD or corrupt files belong in the list.
    WriteAsset(server.uploads_root() / "assets2/other.usda");
    WriteAsset(assets / "readme.txt");
    std::ofstream(assets / "broken.usda") << "not a USD layer\n";
    const json expected = {
        {"/assets/somefolder/chair.usda", {{"name", "chair"}, {"up_axis", "Z"}, {"meters_per_unit", 0.001}}},
        {"/assets/default.usda", {{"name", "default"}, {"up_axis", "Y"}, {"meters_per_unit", 0.01}}},
        {"/assets/y_up.usda", {{"name", "y_up"}, {"up_axis", "Y"}, {"meters_per_unit", 1.0}}},
        {"/assets/table.usd", {{"name", "table"}, {"up_axis", "Z"}, {"meters_per_unit", 0.001}}},
        {"/assets/nested/deep/box.usdc", {{"name", "box"}, {"up_axis", "Z"}, {"meters_per_unit", 0.001}}},
        {"/assets/somefolder/office.chair.usdz",
         {{"name", "office.chair"}, {"up_axis", "Z"}, {"meters_per_unit", 0.001}}}};

    HttpTestClient http;
    const auto response = http.Get(server.base_http_url() + "/api/v1/assets");
    REQUIRE(response.status == 200);
    CHECK(response.headers.at("Content-Type") == "application/json");
    const auto listed = json::parse(response.text).at("assets");
    REQUIRE(listed.is_array());
    REQUIRE(listed.size() == expected.size());
    for (auto asset : listed)
    {
        const auto path = asset.at("path").get<std::string>();
        INFO(path);
        REQUIRE(expected.contains(path));
        asset.erase("path");
        CHECK(asset == expected.at(path));
    }

    const auto filtered = http.Get(server.base_http_url() + "/api/v1/assets?name_contains=chair&extension=usdz");
    REQUIRE(filtered.status == 200);
    const auto matches = json::parse(filtered.text).at("assets");
    REQUIRE(matches.size() == 1);
    CHECK(matches.at(0).at("path") == "/assets/somefolder/office.chair.usdz");
}

TEST_CASE("asset listing anchors paths for USD references and payloads")
{
    TestServer server{TestServer::WithoutThumbnails()};
    server.WaitReady();
    WriteAsset(server.uploads_root() / "assets/somefolder/chair.usda");
    WriteAsset(server.uploads_root() / "worlds/my_world.usda");

    // Path calculation also works for stage paths that have not been created yet.
    const std::vector<std::pair<std::string, std::string>> anchors = {
        {"/worlds/my_world.usda", "../assets/somefolder/chair.usda"},
        {"worlds/my_world.usda", "../assets/somefolder/chair.usda"},
        {"//worlds/my_world.usda", "../assets/somefolder/chair.usda"},
        {"///worlds//my_world.usda", "../assets/somefolder/chair.usda"},
        {"%2Fworlds%2Fmy%20world.usda", "../assets/somefolder/chair.usda"},
        {"/worlds/nested/my_world.usda", "../../assets/somefolder/chair.usda"},
        {"/worlds/./nested//my_world.usda", "../../assets/somefolder/chair.usda"},
        {"/scene.usda", "./assets/somefolder/chair.usda"},
        {"/assets/world.usda", "./somefolder/chair.usda"},
        {"/assets/somefolder/world.usda", "./chair.usda"}};

    HttpTestClient http;
    std::string reference_path;
    for (const auto& [anchor, expected] : anchors)
    {
        INFO(anchor);
        const auto response = http.Get(server.base_http_url() + "/api/v1/assets?anchor_path=" + anchor);
        REQUIRE(response.status == 200);
        const auto assets = json::parse(response.text).at("assets");
        REQUIRE(assets.size() == 1);
        CHECK(assets.at(0).at("path") == expected);
        if (anchor == "/worlds/my_world.usda") reference_path = assets.at(0).at("path").get<std::string>();
    }

    // Consume the actual returned path with USD, checking composition through both arc types.
    const auto stage = pxr::UsdStage::Open((server.uploads_root() / "worlds/my_world.usda").generic_string());
    REQUIRE(stage);
    const auto reference = stage->DefinePrim(pxr::SdfPath("/Referenced"));
    REQUIRE(reference.GetReferences().AddReference(reference_path));
    CHECK(reference.GetTypeName() == pxr::TfToken("Xform"));
    const auto payload = stage->DefinePrim(pxr::SdfPath("/Payload"));
    REQUIRE(payload.GetPayloads().AddPayload(reference_path));
    CHECK(payload.GetTypeName() == pxr::TfToken("Xform"));
}

TEST_CASE("asset listing returns an empty list for a missing or empty assets directory")
{
    TestServer server{TestServer::WithoutThumbnails()};
    server.WaitReady();
    HttpTestClient http;
    const auto missing = http.Get(server.base_http_url() + "/api/v1/assets");
    REQUIRE(missing.status == 200);
    CHECK(json::parse(missing.text) == json{{"assets", json::array()}});

    fs::create_directories(server.uploads_root() / "assets/empty");
    const auto empty = http.Get(server.base_http_url() + "/api/v1/assets");
    REQUIRE(empty.status == 200);
    CHECK(json::parse(empty.text) == json{{"assets", json::array()}});
}

TEST_CASE("asset listing rejects invalid anchor paths")
{
    TestServer server{TestServer::WithoutThumbnails()};
    server.WaitReady();
    HttpTestClient http;
    for (const std::string anchor : {"", "/", "../outside.usda", "/worlds/%2e%2e/outside.usda",
                                     "/worlds/not-usd.txt", "C%3A%5Coutside.usda"})
    {
        INFO(anchor);
        const auto response = http.Get(server.base_http_url() + "/api/v1/assets?anchor_path=" + anchor);
        CHECK(response.status == 400);
        CHECK(json::parse(response.text).at("error") == "invalid_request");
    }
}

TEST_CASE("asset paths are portable across uploads root layouts")
{
    TestServer server{TestServer::WithoutThumbnails()};
    server.WaitReady();
    const fs::path root = server.work_dir() / "volume with spaces/uploads";
    WriteAsset(root / "assets/furniture set/office chair.usda");
    auto relative_root = root.lexically_relative(server.work_dir());
    relative_root.make_preferred(); // Native separators on Windows; API paths must still use '/'.
    std::vector<fs::path> roots = {root, relative_root, fs::path(".") / relative_root / "."};

    const fs::path alias = server.work_dir() / "uploads alias";
    std::error_code ec;
    fs::create_directory_symlink(root, alias, ec);
    if (!ec) roots.push_back(alias);

    for (const auto& configured_root : roots)
    {
        INFO(configured_root.string());
        auto locator = std::make_shared<idtx::utils::UsdFileLocator>(configured_root.string(),
                                                                   (server.work_dir() / "sessions").string());
        FileServingController controller(locator);
        const auto absolute = controller.GetAssetList(crow::request{});
        REQUIRE(absolute.code == 200);
        const auto assets = json::parse(absolute.body).at("assets");
        REQUIRE(assets.size() == 1);
        CHECK(assets.at(0).at("name") == "office chair");
        CHECK(assets.at(0).at("path") == "/assets/furniture set/office chair.usda");

        crow::request request;
        request.url_params = crow::query_string("/api/v1/assets?anchor_path=%2Fworlds%2Fmy%20world.usda");
        const auto relative = controller.GetAssetList(request);
        REQUIRE(relative.code == 200);
        const auto anchored = json::parse(relative.body).at("assets");
        REQUIRE(anchored.size() == 1);
        CHECK(anchored.at(0).at("path") == "../assets/furniture set/office chair.usda");
    }
}

TEST_CASE("asset listing confines symlinks and honors managed stage read permissions")
{
    TestServer server{TestServer::WithoutThumbnails()};
    server.WaitReady();
    const fs::path assets = server.uploads_root() / "assets";
    WriteAsset(assets / "public.usda");
    const fs::path outside = server.work_dir() / "outside/secret.usda";
    WriteAsset(outside);
    std::error_code ec;
    fs::create_symlink(outside, assets / "escaped.usda", ec);
    if (ec)
    {
        MESSAGE("Symlinks unavailable: " << ec.message());
        return;
    }

    auto locator = std::make_shared<idtx::utils::UsdFileLocator>(server.uploads_root().string(),
                                                               (server.work_dir() / "sessions").string());
    idtx::session::StageCatalog catalog(*locator);
    bool replayed = false;
    const auto managed = catalog.Create("alice", json{{"name", "Private world"}}, "private-world", replayed);
    fs::create_symlink(server.uploads_root() / managed.at("usd_file").get<std::string>(), assets / "private.usda");

    FileServingController controller(locator);
    const auto denied = controller.GetAssetList(crow::request{}, "bob");
    REQUIRE(denied.code == 200);
    const auto public_assets = json::parse(denied.body).at("assets");
    REQUIRE(public_assets.size() == 1);
    CHECK(public_assets.at(0).at("path") == "/assets/public.usda");
    const auto allowed = controller.GetAssetList(crow::request{}, "alice");
    REQUIRE(allowed.code == 200);
    CHECK(json::parse(allowed.body).at("assets").size() == 2);

    fs::create_directory_symlink(outside.parent_path(), server.uploads_root() / "escape");
    HttpTestClient http;
    const auto escaped_anchor = http.Get(server.base_http_url() + "/api/v1/assets?anchor_path=/escape/world.usda");
    CHECK(escaped_anchor.status == 403);
    CHECK(json::parse(escaped_anchor.text).at("error") == "forbidden_path");

    fs::remove_all(assets);
    fs::create_directory_symlink(outside.parent_path(), assets);
    const auto escaped_root = http.Get(server.base_http_url() + "/api/v1/assets");
    REQUIRE(escaped_root.status == 200);
    CHECK(json::parse(escaped_root.text).at("assets").empty());
}

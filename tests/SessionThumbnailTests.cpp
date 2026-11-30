#include "thirdparty/doctest/doctest.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <shared_mutex>
#include <string>
#include <thread>

#include <pxr/base/tf/token.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/primSpec.h>

#include "concurrency/SharedLayerLock.h"
#include "session/AuthoringContext.h"
#include "session/SessionManager.h"
#include "support/UsdFixture.h"
#include "thumbnails/PlaceholderThumbnailGenerator.h"
#include "thumbnails/ThumbnailWorker.h"
#include "utils/Uuid.h"

namespace
{
namespace fs = std::filesystem;

struct ThumbnailFiles
{
    fs::path root = fs::temp_directory_path() / ("idtx_thumbnail_" + idtx::utils::GenerateUuidV4());
    ThumbnailFiles() { fs::create_directories(root / "scenes"); }
    ~ThumbnailFiles()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

std::string ReadBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool WaitForBytes(const fs::path& path, const std::string& expected)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    do
    {
        if (ReadBytes(path) == expected) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
} // namespace

TEST_CASE("thumbnails: repeated commits render the reloaded stage and replace the previous image")
{
    bool auto_commit = false;
    SUBCASE("explicit commit") {}
    SUBCASE("auto-commit on shutdown") { auto_commit = true; }

    ThumbnailFiles files;
    const fs::path usd = files.root / "scenes/preview.usda";
    const fs::path thumbnail = files.root / "scenes/thumbs/preview.png";
    idtx::tests::WriteCubeUsda(usd);
    idtx::utils::UsdFileLocator locator(files.root.string(), (files.root / "sessions").string());
    auto generator = std::make_shared<idtx::thumbnails::PlaceholderThumbnailGenerator>(64);
    auto worker = std::make_shared<idtx::thumbnails::ThumbnailWorker>(generator);

    // Generate independent expectations before opening a session, so no cached
    // root layer can mask whether the commit reload preceded thumbnail creation.
    std::string error;
    REQUIRE(generator->Generate(usd, files.root / "before.png", error));
    const std::string before = ReadBytes(files.root / "before.png");
    const auto expected_image = [&](const std::string& label) {
        {
            auto layer = pxr::SdfLayer::FindOrOpen(usd.string());
            layer->SetDefaultPrim(pxr::TfToken(label));
            REQUIRE(layer->Save());
        }
        REQUIRE(generator->Generate(usd, files.root / "expected.png", error));
        return ReadBytes(files.root / "expected.png");
    };
    const std::string first = expected_image("First");
    const std::string second = expected_image("Second");
    REQUIRE(first != before);
    REQUIRE(second != first);
    idtx::tests::WriteCubeUsda(usd);

    {
        idtx::session::SessionManager manager(locator, std::chrono::seconds{0}, 1, worker);
        idtx::session::SessionManager::CreateStatus status;
        auto session = manager.Create("scenes/preview.usda", idtx::dto::SessionMode::CollaborativeEdit,
                                      error, status, auto_commit);
        REQUIRE(session);
        CHECK(manager.SubmitCommitSessionCommand(session->id, error) ==
              idtx::session::CommitStatus::NothingToCommit);
        CHECK_FALSE(fs::exists(thumbnail));

        // Only the sidecar is edited; the generator reads the shared root.
        const auto author_label = [&](const char* label) {
            session->commands->WaitIdle();
            std::shared_lock layers(idtx::concurrency::SharedLayers());
            idtx::session::AuthoringContext context;
            context.session = session.get();
            idtx::session::AuthoringScope scope(context);
            // SdfLayer::IsEmpty ignores metadata-only edits.
            REQUIRE(pxr::SdfCreatePrimInLayer(session->stage->GetSessionLayer(), pxr::SdfPath("/Root")));
            session->stage->GetSessionLayer()->SetDefaultPrim(pxr::TfToken(label));
        };
        author_label("First");
        REQUIRE(manager.SubmitCommitSessionCommand(session->id, error) == idtx::session::CommitStatus::Ok);
        REQUIRE(WaitForBytes(thumbnail, first));

        author_label("Second");
        if (!auto_commit)
            REQUIRE(manager.SubmitCommitSessionCommand(session->id, error) == idtx::session::CommitStatus::Ok);
    }
    // Destruction drains both the manager's reload jobs and the thumbnail jobs.
    worker.reset();
    CHECK(ReadBytes(thumbnail) == second);
}

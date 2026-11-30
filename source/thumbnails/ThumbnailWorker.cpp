#include "thumbnails/ThumbnailWorker.h"

#include <shared_mutex>
#include <utility>

#include "concurrency/SharedLayerLock.h"
#include "utils/UsdFileLocator.h"

namespace idtx
{
namespace thumbnails
{

ThumbnailWorker::ThumbnailWorker(std::shared_ptr<ThumbnailGenerator> generator)
    : m_generator_(std::move(generator))
{
    m_thread_ = std::thread(&ThumbnailWorker::Run, this);
}

ThumbnailWorker::~ThumbnailWorker()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex_);
        m_stop_ = true;
    }
    m_cv_.notify_all();
    if (m_thread_.joinable()) m_thread_.join();
}

void ThumbnailWorker::Submit(std::filesystem::path usd_file, std::filesystem::path out_path)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex_);
        if (m_stop_) return;
        m_queue_.push_back(Job{std::move(usd_file), std::move(out_path)});
    }
    m_cv_.notify_one();
}

idtx::dto::ThumbnailInfo ThumbnailWorker::SubmitForStage(const idtx::utils::UsdFileLocator& locator,
                                                       const std::filesystem::path& relative_path)
{
    namespace fs = std::filesystem;
    idtx::dto::ThumbnailInfo info;
    info.status = idtx::dto::ThumbnailStatus::Failed;
    try
    {
        const fs::path full_path = fs::path(locator.GetRoot()) / relative_path;
        const fs::path thumbs_dir = full_path.parent_path() / "thumbs";
        const fs::path thumb_relative = relative_path.parent_path() / "thumbs" /
                                       (relative_path.stem().string() + Extension());
        std::error_code ec;
        const auto status = locator.EnsureDirectoryInsideRoot(thumbs_dir, ec);
        if (status != idtx::utils::UsdFileLocator::Status::Ok)
        {
            IDTX_LOG(IDTX_ERROR, "Cannot create thumbs directory '{}': {}", thumbs_dir.string(),
                     idtx::utils::UsdFileLocator::StatusToString(status));
            info.error = "Failed to prepare thumbs directory.";
            return info;
        }

        Submit(full_path, fs::path(locator.GetRoot()) / thumb_relative);
        info.status = idtx::dto::ThumbnailStatus::Queued;
        info.path = thumb_relative.generic_string();
    }
    catch (const std::exception& e)
    {
        IDTX_LOG(IDTX_ERROR, "Cannot queue thumbnail for '{}': {}", relative_path.string(), e.what());
        info.status = idtx::dto::ThumbnailStatus::Failed;
        info.error = "Failed to queue thumbnail generation.";
    }
    return info;
}

std::size_t ThumbnailWorker::PendingCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex_);
    return m_queue_.size();
}

void ThumbnailWorker::Run()
{
    while (true)
    {
        Job job;
        {
            std::unique_lock<std::mutex> lock(m_mutex_);
            m_cv_.wait(lock, [this] { return m_stop_ || !m_queue_.empty(); });
            if (m_stop_ && m_queue_.empty()) return;
            job = std::move(m_queue_.front());
            m_queue_.pop_front();
        }

        std::string err;
        try
        {
            // The generator's stage shares layers with session stages and is
            // recomposed by any reload of them, so it lives entirely under
            // the shared lock. A reload waits for the render to finish; this
            // thread is not an executor worker, so no session waits with it.
            std::shared_lock layers(idtx::concurrency::SharedLayers());
            if (!m_generator_->Generate(job.usd_file, job.out_path, err))
            {
                IDTX_LOG(IDTX_ERROR, "Thumbnail generation failed for '{}': {}", job.usd_file.string(), err);
            }
            else
            {
                IDTX_LOG(IDTX_INFO, "Thumbnail generated: {}", job.out_path.string());
            }
        }
        catch (const std::exception& e)
        {
            IDTX_LOG(IDTX_ERROR, "Thumbnail generator threw for '{}': {}", job.usd_file.string(), e.what());
        }
        catch (...)
        {
            IDTX_LOG(IDTX_ERROR, "Thumbnail generator threw unknown exception for '{}'", job.usd_file.string());
        }
    }
}

} // namespace thumbnails
} // namespace idtx

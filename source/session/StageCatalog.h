#pragma once
#include <filesystem>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include "utils/UsdFileLocator.h"

namespace idtx::session
{
// Stage assets have their own identity and ACL, independent of session mode.
// The registry is stored outside the public uploads tree.
class StageCatalog
{
public:
    explicit StageCatalog(utils::UsdFileLocator locator):locator_(std::move(locator)) {}
    nlohmann::json List(const std::string& principal,const std::string& name_filter,
                        std::size_t offset,std::size_t limit,bool eligible_only) const;
    nlohmann::json Create(const std::string& principal,const nlohmann::json& request,
                          const std::string& idempotency_key,bool& replayed);
    nlohmann::json Find(const std::string& stage_id) const;
    nlohmann::json FindByFile(const std::string& usd_file) const;
    bool Allowed(const std::string& usd_file,const std::string& principal,const std::string& permission) const;
    static bool ManagedPath(const std::string& usd_file);
private:
    std::filesystem::path RegistryRoot() const;
    nlohmann::json Records() const;
    nlohmann::json Describe(const nlohmann::json& record,const std::string& principal) const;
    static nlohmann::json Rights(const nlohmann::json& record,const std::string& principal);
    utils::UsdFileLocator locator_;
    static std::mutex mutex_;
};
}

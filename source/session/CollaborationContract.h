#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>
#include "dto/SessionDto.h"
#include "utils/Uuid.h"

namespace idtx::session
{
// Immutable session content policy and authenticated membership are separate
// from per-member negotiated wire features. This object never owns USD state.
struct CollaborationContract
{
    struct Permissions
    {
        bool read = false;
        bool edit = false;
        bool manage = false;
        bool presence_read = false;
        bool presence_publish = false;

        bool Allows(const std::string& permission) const
        {
            if (permission == "read") return read;
            if (permission == "edit") return edit;
            if (permission == "manage") return manage;
            if (permission == "presence_read") return presence_read;
            if (permission == "presence_publish") return presence_publish;
            return false;
        }
        nlohmann::json ToJson() const
        {
            return {{"read",read},{"edit",edit},{"manage",manage},
                    {"presence_read",presence_read},{"presence_publish",presence_publish}};
        }
        static Permissions FromJson(const nlohmann::json& j)
        {
            return {j.value("read",false),j.value("edit",false),j.value("manage",false),
                    j.value("presence_read",false),j.value("presence_publish",false)};
        }
    };
    struct Membership
    {
        std::string id;
        std::string client_id;
        std::string principal;
        std::string role = "observer";
        std::int64_t expires_at = 0;
        Permissions permissions;
        std::set<std::string> features;
        bool revoked = false;
        bool HasFeature(const std::string& feature) const { return features.contains(feature); }
    };

    std::string profile = "embedded-v1";
    dto::SessionMode mode = dto::SessionMode::CollaborativeEdit;
    std::string owner;
    std::string stage_id;
    std::string protected_root = "/World";
    std::string visibility = "private";
    std::size_t capacity = 32;
    std::size_t max_prim_count = 10000;
    static constexpr std::size_t MaxFrameBytes = 1024 * 1024;
    static constexpr std::size_t MaxReceipts = 1024;
    static constexpr std::int64_t MembershipLifetimeSeconds = 3600;

    static std::int64_t Now()
    {
        return std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    static std::set<std::string> CommonFeatures()
    {
        return {"canonical_results_v1","snapshot_v1","typed_attributes_v1","atomic_creation_v1"};
    }
    std::set<std::string> Features() const
    {
        auto result = CommonFeatures();
        if (mode == dto::SessionMode::CollaborativeRuntime) result.insert("runtime_presence_v1");
        return result;
    }
    Permissions Rights(const std::string& principal) const
    {
        std::lock_guard lock(mutex_);
        return RightsLocked(principal);
    }
    bool AuthorizePrincipal(const std::string& principal, const std::string& permission) const
    {
        return Rights(principal).Allows(permission);
    }
    void SetAcl(const nlohmann::json& acl)
    {
        if (!acl.is_object() || acl.size()>256) throw std::invalid_argument("acl must map at most 256 principals to permission objects");
        std::unordered_map<std::string,Permissions> parsed;
        for (auto it=acl.begin(); it!=acl.end(); ++it)
        {
            if (it.key().empty() || it.key().size()>256 || !it.value().is_object())
                throw std::invalid_argument("Invalid ACL entry");
            parsed.emplace(it.key(),Permissions::FromJson(it.value()));
        }
        std::lock_guard lock(mutex_);
        acl_ = std::move(parsed);
    }
    std::optional<Membership> Join(const std::string& principal, std::int64_t token_expiry,
                                   dto::SessionMode requested_mode, const std::set<std::string>& required,
                                   const std::string& role, std::string& error)
    {
        if (requested_mode != mode) { error="mode_mismatch"; return {}; }
        if (role != "observer" && role != "inactive" && role != "participant")
            { error="invalid_role"; return {}; }
        if (mode != dto::SessionMode::CollaborativeRuntime && role == "participant")
            { error="mode_mismatch"; return {}; }
        if(mode != dto::SessionMode::CollaborativeRuntime && required.contains("runtime_presence_v1"))
            { error="mode_mismatch"; return {}; }
        const auto supported = Features();
        for (const auto& feature: required)
            if (!supported.contains(feature)) { error="unsupported_feature"; return {}; }
        if (role == "participant" && !required.contains("runtime_presence_v1"))
            { error="presence_feature_required"; return {}; }
        std::lock_guard lock(mutex_);
        const auto rights=RightsLocked(principal);
        if (principal.empty() || !rights.read || token_expiry <= Now()
            || (role == "participant" && !rights.presence_publish)
            || (required.contains("runtime_presence_v1") && !rights.presence_read && !rights.presence_publish))
            { error="permission_denied"; return {}; }
        // Expired admissions cannot pin capacity indefinitely. Connected ones
        // become invalid immediately and are closed by the socket lifecycle.
        for (auto it=members_.begin();it!=members_.end();)
            if (it->second.revoked || it->second.expires_at<=Now()) it=members_.erase(it); else ++it;
        std::erase_if(connections_,[&](const auto& binding){return !members_.contains(binding.second);});
        if (members_.size() >= capacity) { error="session_full"; return {}; }
        Membership member;
        member.id=utils::GenerateUuidV4();
        member.client_id=utils::GenerateUuidV4();
        member.principal=principal;
        member.role=role;
        member.expires_at=std::min(token_expiry,Now()+MembershipLifetimeSeconds);
        member.permissions=rights;
        member.features=CommonFeatures();
        member.features.insert(required.begin(),required.end());
        members_.emplace(member.id,member);
        return member;
    }
    bool Bind(std::uint64_t connection, const std::string& member_id, const std::string& principal,
              std::int64_t token_expiry, std::string& error)
    {
        std::lock_guard lock(mutex_);
        auto it=members_.find(member_id);
        if (it==members_.end() || it->second.revoked || it->second.expires_at<=Now())
            { error="membership_expired"; return false; }
        if (it->second.principal!=principal || token_expiry<=Now() || !RightsLocked(principal).read)
            { error="permission_denied"; return false; }
        for (const auto& [id, bound]:connections_)
            if (bound==member_id && id!=connection) { error="membership_in_use"; return false; }
        it->second.expires_at=std::min(it->second.expires_at,token_expiry);
        connections_[connection]=member_id;
        return true;
    }
    void Unbind(std::uint64_t connection)
    {
        std::lock_guard lock(mutex_);
        connections_.erase(connection);
    }
    bool Revoke(const std::string& member_id)
    {
        std::lock_guard lock(mutex_);
        auto it=members_.find(member_id);
        if (it==members_.end()) return false;
        it->second.revoked=true;
        return true;
    }
    bool OwnedMembership(const std::string& member_id,const std::string& principal) const
    {
        std::lock_guard lock(mutex_);
        const auto it=members_.find(member_id);
        return it!=members_.end() && it->second.principal==principal;
    }
    std::optional<Membership> MembershipFor(std::uint64_t connection) const
    {
        std::lock_guard lock(mutex_);
        auto bound=connections_.find(connection);
        if (bound==connections_.end()) return {};
        auto member=members_.find(bound->second);
        if (member==members_.end() || member->second.revoked || member->second.expires_at<=Now()) return {};
        Membership result=member->second;
        result.permissions=RightsLocked(result.principal);
        if (!result.permissions.read) return {};
        return result;
    }
    bool Authorize(std::uint64_t connection,const std::string& permission) const
    {
        const auto member=MembershipFor(connection);
        return member && member->permissions.Allows(permission);
    }
    bool LiveMembership(const std::string& id) const {
        std::lock_guard lock(mutex_);
        const auto member=members_.find(id);
        return member!=members_.end() && !member->second.revoked && member->second.expires_at>Now();
    }
    bool AuthorizeMutation(std::uint64_t connection,const std::string& operation,
                           const std::string& path,std::string& error) const
    {
        if (!Authorize(connection,"edit")) { error="permission_denied"; return false; }
        if (operation!="create" && operation!="transform" && operation!="active" && operation!="attributes"
            && operation!="api_schemas")
            { error="operation_not_allowed"; return false; }
        // Create targets a parent; all other operations target a strict child.
        if ((operation=="create" && path==protected_root)
            || (path.size()>protected_root.size()+1 && path.starts_with(protected_root+"/")
                && path.find("..")==std::string::npos)) return true;
        error="protected_root";
        return false;
    }
    bool PropertyAllowed(const std::string& property) const
    {
        static const std::set<std::string> allowed = {
            "visibility","purpose","primvars:displayColor","primvars:displayOpacity",
            "size","radius","height","width","length","axis","doubleSided","extent"};
        return allowed.contains(property);
    }
    nlohmann::json Metadata() const
    {
        std::lock_guard lock(mutex_);
        nlohmann::json acl=nlohmann::json::object();
        for(const auto& [principal,rights]:acl_) acl[principal]=rights.ToJson();
        return {{"profile",profile},{"mode",mode},{"owner",owner},{"stage_id",stage_id},{"protected_root",protected_root},
                {"visibility",visibility},{"capacity",capacity},{"max_prim_count",max_prim_count},{"acl",acl}};
    }
    static std::shared_ptr<CollaborationContract> FromMetadata(const nlohmann::json& j)
    {
        if (j.empty() || j.value("profile","legacy")=="legacy") return {};
        if (j.value("profile","")!="embedded-v1") throw std::invalid_argument("unsupported_profile");
        auto result=std::make_shared<CollaborationContract>();
        result->owner=j.at("owner").get<std::string>();
        result->stage_id=j.value("stage_id","");
        result->mode=j.at("mode").get<dto::SessionMode>();
        if(result->owner.empty() || (result->mode!=dto::SessionMode::CollaborativeEdit
            && result->mode!=dto::SessionMode::CollaborativeRuntime))
            throw std::invalid_argument("invalid_embedded_contract");
        result->protected_root=j.value("protected_root","/World");
        if(result->protected_root!="/World") throw std::invalid_argument("unsupported_root");
        result->visibility=j.value("visibility","private");
        if(result->visibility!="private" && result->visibility!="public")
            throw std::invalid_argument("invalid_visibility");
        result->capacity=j.value("capacity",std::size_t{32});
        if(result->capacity==0 || result->capacity>256) throw std::invalid_argument("invalid_capacity");
        result->max_prim_count=j.value("max_prim_count",std::size_t{10000});
        if(result->max_prim_count==0 || result->max_prim_count>100000)
            throw std::invalid_argument("invalid_prim_quota");
        result->SetAcl(j.value("acl",nlohmann::json::object()));
        return result;
    }
private:
    Permissions RightsLocked(const std::string& principal) const
    {
        if (principal==owner && !owner.empty()) return {true,true,true,true,true};
        const auto it=acl_.find(principal);
        return it==acl_.end()?Permissions{}:it->second;
    }
    mutable std::mutex mutex_;
    std::unordered_map<std::string,Permissions> acl_;
    std::unordered_map<std::string,Membership> members_;
    std::unordered_map<std::uint64_t,std::string> connections_;
};
}

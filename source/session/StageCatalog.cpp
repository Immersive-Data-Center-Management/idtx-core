#include "StageCatalog.h"
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/usdGeom/tokens.h>
#include "CollaborationContract.h"
#include "SessionPersistence.h"
#include "EmbeddedContent.h"
#include "concurrency/SharedLayerLock.h"
#include "utils/Uuid.h"

namespace idtx::session
{
namespace fs=std::filesystem;
using json=nlohmann::json;
std::mutex StageCatalog::mutex_;

fs::path StageCatalog::RegistryRoot() const { return fs::path(locator_.GetSessionRoot())/"catalog"; }
bool StageCatalog::ManagedPath(const std::string& file)
{
    std::string decoded;
    if(!utils::UsdFileLocator::PercentDecode(file,decoded)) decoded=file;
    auto path=fs::path(decoded).lexically_normal().generic_string();
    std::transform(path.begin(),path.end(),path.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
    return path=="worlds" || path.starts_with("worlds/");
}
json StageCatalog::Records() const
{
    json result=json::array();
    std::error_code ec;
    if(!fs::exists(RegistryRoot(),ec)) return result;
    for(const auto& entry:fs::directory_iterator(RegistryRoot()))
        if(entry.is_regular_file() && entry.path().extension()==".json")
            result.push_back(SessionPersistence::ReadCheckpoint(entry.path()));
    return result;
}
json StageCatalog::Rights(const json& record,const std::string& principal)
{
    if(!principal.empty() && record.value("owner","")==principal)
        return CollaborationContract::Permissions{true,true,true,true,true}.ToJson();
    const auto acl=record.value("acl",json::object());
    if(acl.contains(principal)) return CollaborationContract::Permissions::FromJson(acl.at(principal)).ToJson();
    return CollaborationContract::Permissions{}.ToJson();
}
json StageCatalog::Find(const std::string& id) const
{
    std::lock_guard lock(mutex_);
    for(const auto& record:Records()) if(record.value("stage_id","")==id) return record;
    return nullptr;
}
json StageCatalog::FindByFile(const std::string& file) const
{
    std::lock_guard lock(mutex_);
    std::filesystem::path resolved;
    std::string canonical=file;
    if(locator_.Resolve(file,resolved)==utils::UsdFileLocator::Status::Ok)
        locator_.ToUploadsRelative(resolved,canonical);
    for(const auto& record:Records())
    {
        if(record.value("usd_file","")==canonical) return record;
        std::error_code ec;
        if(!resolved.empty() && fs::equivalent(resolved,fs::path(locator_.GetRoot())/record.at("usd_file").get<std::string>(),ec) && !ec)
            return record;
    }
    return nullptr;
}
bool StageCatalog::Allowed(const std::string& file,const std::string& principal,const std::string& permission) const
{
    const auto record=FindByFile(file);
    if(record.is_null())
    {
        if(ManagedPath(file)) return false;
        fs::path resolved;
        if(locator_.Resolve(file,resolved)==utils::UsdFileLocator::Status::Ok)
        {
            std::error_code ec;
            const auto physical=fs::relative(fs::canonical(resolved),fs::canonical(locator_.GetRoot()),ec);
            if(!ec && ManagedPath(physical.generic_string())) return false;
        }
        return true;
    }
    return record.value("state","")=="ready" && Rights(record,principal).value(permission,false);
}
json StageCatalog::Describe(const json& record,const std::string& principal) const
{
    const std::string file=record.at("usd_file");
    fs::path resolved;
    json reasons=json::array();
    json meters_per_unit=nullptr;
    std::string revision;
    if(locator_.Resolve(file,resolved)!=utils::UsdFileLocator::Status::Ok) reasons.push_back("source_missing");
    else
    {
        revision=SessionPersistence::SourceRevision(resolved);
        std::shared_lock layers(idtx::concurrency::SharedLayers());
        const auto layer=pxr::SdfLayer::FindOrOpen(resolved.string());
        std::string reason;
        if(!layer) reasons.push_back("stage_open_failed");
        else
        {
            // Read only metadata authored on this root layer, without USD
            // fallbacks or opinions from sublayers or the default prim.
            double units=0.0;
            if(layer->HasField(pxr::SdfPath::AbsoluteRootPath(),pxr::UsdGeomTokens->metersPerUnit,&units))
                meters_per_unit=units;
            if(!EligibleLayer(layer,locator_,reason)) reasons.push_back(reason);
        }
    }
    if(record.value("state","ready")!="ready") reasons.push_back("creation_incomplete");
    const bool managed=record.contains("owner");
    if(!managed) reasons.push_back("unmanaged_asset_requires_stage_creation");
    return {{"stage_id",record.at("stage_id")},{"usd_file",file},{"name",record.value("name",file)},
        {"meters_per_unit",meters_per_unit},
        {"up_axis",managed?record.at("request").at("up_axis"):json(nullptr)},
        {"revision",revision},{"collaboration_root","/World"},{"eligible",reasons.empty()},
        {"eligibility_reasons",reasons},{"profiles",reasons.empty()?json::array({"embedded-v1"}):json::array()},
        {"template",record.value("template","imported")},
        {"permissions",managed?Rights(record,principal):CollaborationContract::Permissions{true,true,true,false,false}.ToJson()}};
}
json StageCatalog::List(const std::string& principal,const std::string& filter,std::size_t offset,std::size_t limit,bool eligible_only) const
{
    std::map<std::string,json> by_file;
    {
        std::lock_guard lock(mutex_);
        for(const auto& record:Records()) by_file.emplace(record.at("usd_file").get<std::string>(),record);
    }
    // Describing a stage checks its dependency ACLs through this catalog too.
    std::error_code ec;
    if(fs::exists(locator_.GetRoot(),ec))
        for(const auto& entry:fs::recursive_directory_iterator(locator_.GetRoot(),fs::directory_options::skip_permission_denied))
        {
            if(!entry.is_regular_file() || !utils::UsdFileLocator::IsUsdFilename(entry.path().filename().string())) continue;
            std::string relative;
            if(locator_.ToUploadsRelative(entry.path(),relative)!=utils::UsdFileLocator::Status::Ok || ManagedPath(relative)) continue;
            by_file.try_emplace(relative,json{{"stage_id","file:"+relative},{"usd_file",relative},{"name",entry.path().stem().string()}});
        }
    json matching=json::array();
    for(const auto& [file,record]:by_file)
    {
        if(record.contains("owner") && !Rights(record,principal).value("read",false)) continue;
        if(!filter.empty() && record.value("name",file).find(filter)==std::string::npos) continue;
        auto item=Describe(record,principal);
        if(!eligible_only || item.at("eligible").get<bool>()) matching.push_back(std::move(item));
    }
    json page=json::array();
    for(std::size_t i=std::min(offset,matching.size());i<matching.size() && page.size()<limit;++i) page.push_back(matching[i]);
    return {{"stages",page},{"offset",offset},{"limit",limit},{"total",matching.size()},
            {"next_offset",offset+page.size()<matching.size()?json(offset+page.size()):json(nullptr)}};
}
json StageCatalog::Create(const std::string& principal,const json& request,const std::string& key,bool& replayed)
{
    if(!request.is_object()) throw std::invalid_argument("invalid_request");
    static const std::set<std::string> fields={"name","template","idempotency_key","collaboration_root","meters_per_unit","up_axis","acl"};
    for(auto it=request.begin();it!=request.end();++it)
        if(!fields.contains(it.key())) throw std::invalid_argument("unsupported_stage_field");
    if(principal.empty()) throw std::invalid_argument("authentication_required");
    if(key.empty() || key.size()>128) throw std::invalid_argument("idempotency_key_required");
    const auto name=request.at("name").get<std::string>();
    if(name.empty() || name.size()>128 || std::any_of(name.begin(),name.end(),[](unsigned char c){return c<32;}))
        throw std::invalid_argument("invalid_stage_name");
    if(request.value("template","empty")!="empty") throw std::invalid_argument("unsupported_template");
    if(request.value("collaboration_root","/World")!="/World") throw std::invalid_argument("unsupported_root");
    const auto axis=request.value("up_axis","Y");
    const double units=request.value("meters_per_unit",1.0);
    if(axis!="Y" || !std::isfinite(units) || units!=1.0)
        throw std::invalid_argument("invalid_stage_units");
    CollaborationContract validator;
    validator.SetAcl(request.value("acl",json::object()));
    const auto canonical=json{{"name",name},{"template","empty"},{"up_axis",axis},{"meters_per_unit",units},
        {"acl",validator.Metadata().at("acl")},{"collaboration_root","/World"}};
    std::unique_lock lock(mutex_);
    json record;
    for(const auto& existing:Records())
        if(existing.value("owner","")==principal && existing.value("idempotency_key","")==key)
        {
            if(existing.at("request")!=canonical) throw std::invalid_argument("idempotency_key_conflict");
            record=existing; replayed=true; break;
        }
    if(record.is_null())
    {
        replayed=false;
        const auto id=utils::GenerateUuidV4();
        record={{"format",1},{"stage_id",id},{"usd_file","worlds/"+id+".usda"},{"owner",principal},{"acl",canonical.at("acl")},
                {"name",name},{"template","empty"},{"idempotency_key",key},{"request",canonical},{"state","creating"}};
    }
    const auto record_path=RegistryRoot()/(record.at("stage_id").get<std::string>()+".json");
    std::string error;
    fs::create_directories(RegistryRoot());
    if(record.at("state")!="ready")
    {
        // Publish ACL before source bytes: an interrupted creation fails closed
        // on every raw-file route and can be completed by the same retry key.
        if(!SessionPersistence::WriteCheckpoint(record_path,record,error)) throw std::runtime_error(error);
        const auto destination=fs::path(locator_.GetRoot())/record.at("usd_file").get<std::string>();
        std::error_code ec;
        if(locator_.EnsureDirectoryInsideRoot(destination.parent_path(),ec)!=utils::UsdFileLocator::Status::Ok)
            throw std::runtime_error("stage_directory_unavailable");
        const auto temporary=destination.string()+".creating";
        {
            std::ofstream output(temporary,std::ios::binary|std::ios::trunc);
            output<<"#usda 1.0\n(\n    defaultPrim = \"World\"\n    metersPerUnit = "
                  <<std::setprecision(17)<<units<<"\n    upAxis = \""<<axis<<"\"\n)\ndef Xform \"World\"\n{\n}\n";
            output.flush();
            if(!output) throw std::runtime_error("stage_write_failed");
        }
        if(!SessionPersistence::AtomicReplace(temporary,destination,error)) throw std::runtime_error(error);
        record["state"]="ready";
        if(!SessionPersistence::WriteCheckpoint(record_path,record,error)) throw std::runtime_error(error);
    }
    lock.unlock();
    return Describe(record,principal);
}
}

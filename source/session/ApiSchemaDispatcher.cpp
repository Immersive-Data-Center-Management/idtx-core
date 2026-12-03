#include "ApiSchemaDispatcher.h"

#include <set>
#include <unordered_map>
#include <utility>

#include <pxr/base/tf/errorMark.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/usd/sdf/changeBlock.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/listOp.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/schemaRegistry.h>
#include <pxr/usd/usd/tokens.h>

namespace idtx::session
{
namespace
{

using Reason = idtxcore::ApiSchemaFailureReason;

constexpr std::pair<idtxcore::ApiSchemaListOpType, pxr::SdfListOpType> kListOpTypes[] = {
    {idtxcore::API_SCHEMA_LIST_OP_EXPLICIT,  pxr::SdfListOpTypeExplicit},
    {idtxcore::API_SCHEMA_LIST_OP_ADDED,     pxr::SdfListOpTypeAdded},
    {idtxcore::API_SCHEMA_LIST_OP_PREPENDED, pxr::SdfListOpTypePrepended},
    {idtxcore::API_SCHEMA_LIST_OP_APPENDED,  pxr::SdfListOpTypeAppended},
    {idtxcore::API_SCHEMA_LIST_OP_DELETED,   pxr::SdfListOpTypeDeleted},
    {idtxcore::API_SCHEMA_LIST_OP_ORDERED,   pxr::SdfListOpTypeOrdered},
};

bool ToSdf(idtxcore::ApiSchemaListOpType type, pxr::SdfListOpType& out)
{
    for (const auto& [wire, sdf] : kListOpTypes)
        if (type == wire) { out = sdf; return true; }
    return false;
}

idtxcore::ApiSchemaError Error(int operation, int schema, const std::string& name,
                              Reason reason, const std::string& detail)
{
    idtxcore::ApiSchemaError error;
    error.set_operation_index(operation);
    if (schema >= 0) error.set_schema_index(schema);
    error.set_name(name);
    error.set_reason(reason);
    error.set_detail(detail);
    return error;
}

void FailOperation(std::vector<idtxcore::ApiSchemaError>& errors,
                   const idtxcore::ApiSchemaListOperation& op, int index,
                   Reason reason, const std::string& detail)
{
    if (op.schemas().empty()) errors.push_back(Error(index, -1, "", reason, detail));
    for (int i = 0; i < op.schemas_size(); ++i)
        errors.push_back(Error(index, i, op.schemas(i), reason, detail));
}

Reason ValidatePrim(const pxr::UsdStageRefPtr& stage, const std::string& path,
                    pxr::UsdPrim& prim, std::string& detail)
{
    detail = "Target must be an absolute path to a defined prim";
    if (!stage || path.empty() || path.find('\0') != std::string::npos ||
        !pxr::SdfPath::IsValidPathString(path))
        return idtxcore::API_SCHEMA_FAILURE_PRIM_NOT_FOUND;
    const pxr::SdfPath sdf_path(path);
    if (!sdf_path.IsAbsolutePath() || !sdf_path.IsPrimPath() ||
        sdf_path.ContainsPrimVariantSelection())
        return idtxcore::API_SCHEMA_FAILURE_PRIM_NOT_FOUND;
    prim = stage->GetPrimAtPath(sdf_path);
    if (!prim || !prim.IsDefined()) return idtxcore::API_SCHEMA_FAILURE_PRIM_NOT_FOUND;
    if (!prim.IsActive() || prim.IsInstanceProxy() || prim.IsInPrototype())
    {
        detail = "Inactive prims, instance proxies and prototypes are not editable";
        return idtxcore::API_SCHEMA_FAILURE_PRIM_NOT_EDITABLE;
    }
    return idtxcore::API_SCHEMA_FAILURE_UNSPECIFIED;
}

Reason ValidateSchema(const pxr::UsdPrim& prim, const std::string& name,
                      pxr::SdfListOpType type, std::string& detail)
{
    if (name.find('\0') != std::string::npos || !pxr::SdfPath::IsValidNamespacedIdentifier(name))
    {
        detail = "Expected a USD schema identifier or SchemaAPI:instance name";
        return idtxcore::API_SCHEMA_FAILURE_INVALID_NAME;
    }

    // Removing/reordering an existing opinion must also work when its plugin
    // is unavailable, or its original application is no longer allowed.
    if (type == pxr::SdfListOpTypeDeleted || type == pxr::SdfListOpTypeOrdered)
        return idtxcore::API_SCHEMA_FAILURE_UNSPECIFIED;

    const auto [schema, instance] =
        pxr::UsdSchemaRegistry::GetTypeNameAndInstance(pxr::TfToken(name));
    if (!pxr::UsdSchemaRegistry::FindSchemaInfo(schema))
    {
        detail = "Schema identifier is not registered on the server";
        return idtxcore::API_SCHEMA_FAILURE_UNKNOWN_SCHEMA;
    }
    if (!pxr::UsdSchemaRegistry::IsAppliedAPISchema(schema))
    {
        detail = "Schema is not a single-apply or multiple-apply API schema";
        return idtxcore::API_SCHEMA_FAILURE_NOT_APPLIED_SCHEMA;
    }

    const bool multiple = pxr::UsdSchemaRegistry::IsMultipleApplyAPISchema(schema);
    if (multiple ? !pxr::UsdSchemaRegistry::IsAllowedAPISchemaInstanceName(schema, instance)
                 : !instance.IsEmpty())
    {
        detail = multiple ? "Multiple-apply schema requires an allowed instance name"
                          : "Single-apply schema cannot have an instance name";
        return idtxcore::API_SCHEMA_FAILURE_INVALID_INSTANCE;
    }
    const bool can_apply = multiple ? prim.CanApplyAPI(schema, instance, &detail)
                                    : prim.CanApplyAPI(schema, &detail);
    return can_apply ? idtxcore::API_SCHEMA_FAILURE_UNSPECIFIED
                     : idtxcore::API_SCHEMA_FAILURE_CANNOT_APPLY;
}

// Only newly created, now-inert overs are removed after a failed field write.
void RemoveNewInertParents(const pxr::SdfLayerHandle& layer, pxr::SdfPath path,
                          const std::set<pxr::SdfPath>& preexisting)
{
    for (; !path.IsEmpty() && path != pxr::SdfPath::AbsoluteRootPath(); path = path.GetParentPath())
    {
        if (preexisting.count(path)) break;
        const auto spec = layer->GetPrimAtPath(path);
        if (!spec) continue;
        if (!spec->IsInert()) break;
        const auto parent = path.GetParentPath() == pxr::SdfPath::AbsoluteRootPath()
            ? layer->GetPseudoRoot() : layer->GetPrimAtPath(path.GetParentPath());
        if (!parent || !parent->RemoveNameChild(spec)) break;
    }
}

} // namespace

std::vector<idtxcore::ApiSchemaError> ApiSchemaDispatcher::AllFailed(
    const idtxcore::SetPrimApiSchemasRequest& request, Reason reason, const std::string& detail)
{
    std::vector<idtxcore::ApiSchemaError> errors;
    for (int i = 0; i < request.operations_size(); ++i)
        FailOperation(errors, request.operations(i), i, reason, detail);
    return errors;
}

ApiSchemaDispatcher::AuthoringResult ApiSchemaDispatcher::Author(
    const pxr::UsdStageRefPtr& stage, const idtxcore::SetPrimApiSchemasRequest& request)
{
    AuthoringResult result;
    if (request.operations().empty()) return result;

    pxr::UsdPrim prim;
    std::string detail;
    const Reason prim_reason = ValidatePrim(stage, request.prim_path(), prim, detail);
    if (prim_reason != idtxcore::API_SCHEMA_FAILURE_UNSPECIFIED)
    {
        result.failed = AllFailed(request, prim_reason, detail);
        return result;
    }

    const auto& target = stage->GetEditTarget();
    const auto layer = target.GetLayer();
    const pxr::SdfPath path = target.MapToSpecPath(prim.GetPath());
    if (!layer || path.IsEmpty() || !layer->PermissionToEdit())
    {
        result.failed = AllFailed(request, idtxcore::API_SCHEMA_FAILURE_NOT_AUTHORABLE,
                                 "The edit target is not writable or cannot map the prim path");
        return result;
    }

    const auto existing = layer->GetPrimAtPath(path);
    const bool had_field = existing && existing->HasInfo(pxr::UsdTokens->apiSchemas);
    const pxr::VtValue previous = had_field ? existing->GetInfo(pxr::UsdTokens->apiSchemas) : pxr::VtValue();
    if (had_field && !previous.IsHolding<pxr::SdfTokenListOp>())
    {
        result.failed = AllFailed(request, idtxcore::API_SCHEMA_FAILURE_NOT_AUTHORABLE,
                                 "Existing apiSchemas metadata is not a token list op");
        return result;
    }
    pxr::SdfTokenListOp edited = had_field ? previous.Get<pxr::SdfTokenListOp>() : pxr::SdfTokenListOp();

    // Prebuild both outcomes. No wire/result allocation happens after mutation.
    std::vector<idtxcore::ApiSchemaError> write_failed;
    for (int i = 0; i < request.operations_size(); ++i)
    {
        const auto& op = request.operations(i);
        pxr::SdfListOpType type;
        if (!ToSdf(op.type(), type))
        {
            FailOperation(result.failed, op, i, idtxcore::API_SCHEMA_FAILURE_INVALID_OPERATION,
                          "Unknown or unspecified API-schema list operation");
            FailOperation(write_failed, op, i, idtxcore::API_SCHEMA_FAILURE_INVALID_OPERATION,
                          "Unknown or unspecified API-schema list operation");
            continue;
        }

        std::unordered_map<std::string, int> counts;
        for (const auto& name : op.schemas()) ++counts[name];
        idtxcore::ApiSchemaListOperation authored;
        authored.set_type(op.type());
        pxr::TfTokenVector names;
        for (int j = 0; j < op.schemas_size(); ++j)
        {
            const std::string& name = op.schemas(j);
            detail.clear();
            Reason reason;
            if (counts[name] != 1)
            {
                reason = idtxcore::API_SCHEMA_FAILURE_DUPLICATE_SCHEMA;
                detail = "Schema occurs more than once in this operation";
            }
            else reason = ValidateSchema(prim, name, type, detail);

            if (reason != idtxcore::API_SCHEMA_FAILURE_UNSPECIFIED)
            {
                auto error = Error(i, j, name, reason, detail);
                result.failed.push_back(error);
                write_failed.push_back(std::move(error));
                continue;
            }
            names.emplace_back(name);
            authored.add_schemas(name);
            write_failed.push_back(Error(i, j, name, idtxcore::API_SCHEMA_FAILURE_NOT_AUTHORABLE,
                                         "USD could not author apiSchemas metadata in the edit target"));
        }

        // Dropping every invalid schema must never turn a failed explicit
        // replacement into an explicit-empty opinion that removes valid APIs.
        if (!op.schemas().empty() && names.empty()) continue;
        if (op.schemas().empty())
            write_failed.push_back(Error(i, -1, "", idtxcore::API_SCHEMA_FAILURE_NOT_AUTHORABLE,
                                         "USD could not author apiSchemas metadata in the edit target"));
        edited.SetItems(names, type); // unique, validated tokens; no stage access
        result.authored.push_back(std::move(authored));
    }
    if (result.authored.empty()) return result;

    std::set<pxr::SdfPath> preexisting;
    for (auto p = path; !p.IsEmpty() && p != pxr::SdfPath::AbsoluteRootPath(); p = p.GetParentPath())
        if (layer->GetPrimAtPath(p)) preexisting.insert(p);
    const pxr::VtValue value(edited);
    bool written = false;
    {
        pxr::SdfChangeBlock block;
        pxr::TfErrorMark mark;
        try
        {
            const auto spec = pxr::SdfCreatePrimInLayer(layer, path);
            if (spec)
            {
                spec->SetInfo(pxr::UsdTokens->apiSchemas, value);
                written = mark.IsClean() && spec->HasInfo(pxr::UsdTokens->apiSchemas) &&
                          spec->GetInfo(pxr::UsdTokens->apiSchemas) == value;
            }
        }
        catch (...) { written = false; }
        if (!written)
        {
            if (const auto spec = layer->GetPrimAtPath(path))
            {
                if (had_field) spec->SetInfo(pxr::UsdTokens->apiSchemas, previous);
                else spec->ClearInfo(pxr::UsdTokens->apiSchemas);
            }
            RemoveNewInertParents(layer, path, preexisting);
        }
        mark.Clear();
    }
    result.authored_any = written;
    if (!written)
    {
        result.authored.clear();
        result.failed.swap(write_failed);
    }
    return result;
}

bool ApiSchemaDispatcher::ReadAuthoredApiSchemas(
    const pxr::SdfPrimSpecHandle& prim,
    std::vector<idtxcore::ApiSchemaListOperation>& operations)
{
    operations.clear();
    if (!prim || !prim->HasInfo(pxr::UsdTokens->apiSchemas)) return false;
    const pxr::VtValue value = prim->GetInfo(pxr::UsdTokens->apiSchemas);
    if (!value.IsHolding<pxr::SdfTokenListOp>()) return false;
    const auto& list = value.UncheckedGet<pxr::SdfTokenListOp>();
    for (const auto& [wire, sdf] : kListOpTypes)
    {
        if (list.IsExplicit() != (sdf == pxr::SdfListOpTypeExplicit)) continue;
        const auto& items = list.GetItems(sdf);
        if (items.empty() && !list.IsExplicit()) continue;
        idtxcore::ApiSchemaListOperation op;
        op.set_type(wire);
        for (const auto& name : items) op.add_schemas(name.GetString());
        operations.push_back(std::move(op));
    }
    return true;
}

} // namespace idtx::session

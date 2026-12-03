/**
 * @file ApiSchemaDispatcher.h
 * @brief Generic apiSchemas list-edit authoring with per-schema failures.
 */
#pragma once

#include <string>
#include <vector>

#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/usd/stage.h>

#include <idtx/proto/api_schema.pb.h>

namespace idtx::session
{

class ApiSchemaDispatcher
{
public:
    struct AuthoringResult
    {
        bool authored_any = false;
        std::vector<idtxcore::ApiSchemaListOperation> authored;
        std::vector<idtxcore::ApiSchemaError> failed;
    };

    /**
     * Validate each schema on an active, defined prim, then author the valid
     * list-edit buckets into the stage's edit target. Each operation replaces
     * its SdfTokenListOp bucket, in request order. A wholly invalid nonempty
     * bucket is skipped. Reads/validation and wire encoding precede the single
     * Sdf write; a failed write restores the old metadata and any new overs.
     * Call on the session consumer with its edit target set to the session layer.
     */
    static AuthoringResult Author(const pxr::UsdStageRefPtr& stage,
                                  const idtxcore::SetPrimApiSchemasRequest& request);

    /// Encode authored apiSchemas metadata, including explicit-empty, directly
    /// from Sdf for snapshots (also works beneath inactive prims). The caller
    /// checks HasInfo(apiSchemas); false means present data could not be encoded.
    /// Replay onto an empty non-explicit list op, not the composed schema list.
    static bool ReadAuthoredApiSchemas(
        const pxr::SdfPrimSpecHandle& prim,
        std::vector<idtxcore::ApiSchemaListOperation>& operations);

    /// One error per schema, or per operation with an empty array. Shared by
    /// authoring and transport rejections so both identify the original indices.
    static std::vector<idtxcore::ApiSchemaError> AllFailed(
        const idtxcore::SetPrimApiSchemasRequest& request,
        idtxcore::ApiSchemaFailureReason reason, const std::string& detail);
};

} // namespace idtx::session

// Stage-level checks of authored list edits and their composed USD effects.
#include "thirdparty/doctest/doctest.h"

#include <string>
#include <vector>

#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/listOp.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/references.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/tokens.h>

#include "session/ApiSchemaDispatcher.h"
#include "support/ProtoHelpers.h"

using idtx::session::ApiSchemaDispatcher;
using idtx::tests::MakeApiSchemaListOperation;
using namespace idtxcore;

namespace
{
pxr::TfTokenVector Tokens(const std::vector<std::string>& names)
{
    pxr::TfTokenVector out;
    for (const auto& name : names) out.emplace_back(name);
    return out;
}

pxr::UsdStageRefPtr Stage(const std::vector<std::string>& schemas = {}, const char* type = "Xform")
{
    auto stage = pxr::UsdStage::CreateInMemory();
    auto prim = stage->DefinePrim(pxr::SdfPath("/Root"), pxr::TfToken(type));
    if (!schemas.empty())
        REQUIRE(prim.SetMetadata(pxr::UsdTokens->apiSchemas, pxr::SdfTokenListOp::CreateExplicit(Tokens(schemas))));
    stage->SetEditTarget(pxr::UsdEditTarget(stage->GetSessionLayer()));
    return stage;
}

SetPrimApiSchemasRequest Request(const std::vector<ApiSchemaListOperation>& operations,
                                const std::string& path = "/Root")
{
    SetPrimApiSchemasRequest req;
    req.set_prim_path(path);
    for (const auto& op : operations) *req.add_operations() = op;
    return req;
}

pxr::SdfTokenListOp Authored(const pxr::UsdStageRefPtr& stage)
{
    const auto spec = stage->GetSessionLayer()->GetPrimAtPath(pxr::SdfPath("/Root"));
    REQUIRE(spec);
    const auto value = spec->GetInfo(pxr::UsdTokens->apiSchemas);
    REQUIRE(value.IsHolding<pxr::SdfTokenListOp>());
    return value.Get<pxr::SdfTokenListOp>();
}

pxr::TfTokenVector Applied(const pxr::UsdStageRefPtr& stage)
{
    return stage->GetPrimAtPath(pxr::SdfPath("/Root")).GetAppliedSchemas();
}
} // namespace

TEST_CASE("api schemas: every USD list operation authors its bucket and composes over weaker schemas")
{
    struct Case
    {
        ApiSchemaListOpType type;
        pxr::SdfListOpType sdf_type;
        std::vector<std::string> names;
        std::vector<std::string> expected;
    };
    const std::vector<Case> cases = {
        {API_SCHEMA_LIST_OP_EXPLICIT, pxr::SdfListOpTypeExplicit,
         {"CollectionAPI:b", "CollectionAPI:c"}, {"CollectionAPI:b", "CollectionAPI:c"}},
        {API_SCHEMA_LIST_OP_ADDED, pxr::SdfListOpTypeAdded,
         {"CollectionAPI:c", "CollectionAPI:b"}, {"CollectionAPI:a", "CollectionAPI:b", "CollectionAPI:c"}},
        {API_SCHEMA_LIST_OP_PREPENDED, pxr::SdfListOpTypePrepended,
         {"CollectionAPI:b", "CollectionAPI:c"}, {"CollectionAPI:b", "CollectionAPI:c", "CollectionAPI:a"}},
        {API_SCHEMA_LIST_OP_APPENDED, pxr::SdfListOpTypeAppended,
         {"CollectionAPI:a", "CollectionAPI:c"}, {"CollectionAPI:b", "CollectionAPI:a", "CollectionAPI:c"}},
        {API_SCHEMA_LIST_OP_DELETED, pxr::SdfListOpTypeDeleted,
         {"CollectionAPI:a"}, {"CollectionAPI:b"}},
        {API_SCHEMA_LIST_OP_ORDERED, pxr::SdfListOpTypeOrdered,
         {"CollectionAPI:b", "CollectionAPI:a"}, {"CollectionAPI:b", "CollectionAPI:a"}},
    };
    for (const auto& c : cases)
    {
        CAPTURE(c.type);
        const auto stage = Stage({"CollectionAPI:a", "CollectionAPI:b"});
        const auto result = ApiSchemaDispatcher::Author(stage, Request({MakeApiSchemaListOperation(c.type, c.names)}));
        REQUIRE(result.authored_any);
        CHECK(result.failed.empty());
        REQUIRE(result.authored.size() == 1);
        CHECK(Authored(stage).GetItems(c.sdf_type) == Tokens(c.names));
        CHECK(Applied(stage) == Tokens(c.expected));
        // Authoring must leave weaker layers untouched.
        CHECK(stage->GetRootLayer()->GetPrimAtPath(pxr::SdfPath("/Root"))
                  ->GetInfo(pxr::UsdTokens->apiSchemas).Get<pxr::SdfTokenListOp>().GetExplicitItems()
              == Tokens({"CollectionAPI:a", "CollectionAPI:b"}));
    }
}

TEST_CASE("api schemas: a mixed request preserves all non-explicit buckets and requested order")
{
    const auto stage = Stage({"CollectionAPI:a", "CollectionAPI:b"});
    const auto operations = std::vector<ApiSchemaListOperation>{
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_DELETED, {"CollectionAPI:a"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"CollectionAPI:c", "CollectionAPI:d"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED, {"CollectionAPI:e"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ADDED, {"CollectionAPI:f"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ORDERED,
                                  {"CollectionAPI:e", "CollectionAPI:c", "CollectionAPI:d", "CollectionAPI:b", "CollectionAPI:f"}),
    };
    const auto result = ApiSchemaDispatcher::Author(stage, Request(operations));
    REQUIRE(result.authored_any);
    CHECK(result.failed.empty());
    REQUIRE(result.authored.size() == operations.size());
    for (std::size_t i = 0; i < operations.size(); ++i)
        CHECK(result.authored[i].SerializeAsString() == operations[i].SerializeAsString());
    CHECK(Applied(stage) == Tokens({"CollectionAPI:e", "CollectionAPI:c", "CollectionAPI:d", "CollectionAPI:b", "CollectionAPI:f"}));

    // Replacing a bucket preserves the other buckets and the weaker opinion.
    REQUIRE(ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"CollectionAPI:g"})})).authored_any);
    const auto stored = Authored(stage);
    CHECK(stored.GetPrependedItems() == Tokens({"CollectionAPI:g"}));
    CHECK(stored.GetDeletedItems() == Tokens({"CollectionAPI:a"}));
    CHECK(stored.GetAppendedItems() == Tokens({"CollectionAPI:e"}));
    CHECK(stored.GetAddedItems() == Tokens({"CollectionAPI:f"}));
    CHECK(stored.GetOrderedItems().size() == 5);
}

TEST_CASE("api schemas: partial success spans schema families and multiple-apply instances")
{
    const auto stage = Stage();
    const auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED,
            {"PhysicsRigidBodyAPI", "UnknownAPI", "CollectionAPI:parts", "MaterialBindingAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED,
            {"GeomModelAPI", "CollectionAPI", "MotionAPI:invalid", "PrimvarsAPI", "Cube", "bad/name"}),
    }));
    REQUIRE(result.authored_any);
    REQUIRE(result.authored.size() == 2);
    CHECK(result.authored[0].schemas_size() == 3);
    CHECK(result.authored[1].schemas_size() == 1);
    CHECK(Applied(stage) == Tokens({"PhysicsRigidBodyAPI", "CollectionAPI:parts", "MaterialBindingAPI", "GeomModelAPI"}));
    REQUIRE(result.failed.size() == 6);
    CHECK(result.failed[0].reason() == API_SCHEMA_FAILURE_UNKNOWN_SCHEMA);
    CHECK(result.failed[0].name() == "UnknownAPI");
    CHECK(result.failed[0].operation_index() == 0);
    CHECK(result.failed[0].schema_index() == 1);
    CHECK(result.failed[1].reason() == API_SCHEMA_FAILURE_INVALID_INSTANCE);
    CHECK(result.failed[2].reason() == API_SCHEMA_FAILURE_INVALID_INSTANCE);
    CHECK(result.failed[3].reason() == API_SCHEMA_FAILURE_NOT_APPLIED_SCHEMA);
    CHECK(result.failed[4].reason() == API_SCHEMA_FAILURE_NOT_APPLIED_SCHEMA);
    CHECK(result.failed[5].reason() == API_SCHEMA_FAILURE_INVALID_NAME);
    for (const auto& error : result.failed)
    {
        CHECK(error.has_schema_index());
        CHECK_FALSE(error.detail().empty());
    }
}

TEST_CASE("api schemas: applicability and instance restrictions fail only the offending schemas")
{
    const auto stage = Stage({}, ""); // VisibilityAPI requires an Imageable prim.
    const auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED,
            {"VisibilityAPI", "CollectionAPI:includes", "CollectionAPI:group:parts", "GeomModelAPI"})}));
    REQUIRE(result.authored_any);
    REQUIRE(result.failed.size() == 2);
    CHECK(result.failed[0].reason() == API_SCHEMA_FAILURE_CANNOT_APPLY);
    CHECK(result.failed[0].detail().find("Imageable") != std::string::npos);
    CHECK(result.failed[1].reason() == API_SCHEMA_FAILURE_INVALID_INSTANCE);
    CHECK(Applied(stage) == Tokens({"CollectionAPI:group:parts", "GeomModelAPI"}));
}

TEST_CASE("api schemas: invalid and duplicate entries leave valid siblings authorable")
{
    const auto stage = Stage();
    const auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(static_cast<ApiSchemaListOpType>(999), {"MotionAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_UNSPECIFIED, {}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED,
                                  {"GeomModelAPI", "MotionAPI", "GeomModelAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED, {"CollectionAPI:parts"})}));
    REQUIRE(result.authored_any);
    REQUIRE(result.failed.size() == 4);
    CHECK(result.failed[0].reason() == API_SCHEMA_FAILURE_INVALID_OPERATION);
    CHECK(result.failed[1].reason() == API_SCHEMA_FAILURE_INVALID_OPERATION);
    CHECK_FALSE(result.failed[1].has_schema_index());
    CHECK(result.failed[2].reason() == API_SCHEMA_FAILURE_DUPLICATE_SCHEMA);
    CHECK(result.failed[2].schema_index() == 0);
    CHECK(result.failed[3].reason() == API_SCHEMA_FAILURE_DUPLICATE_SCHEMA);
    CHECK(result.failed[3].schema_index() == 2);
    CHECK(Applied(stage) == Tokens({"MotionAPI", "CollectionAPI:parts"}));
}

TEST_CASE("api schemas: empty arrays clear buckets but wholly invalid arrays do not")
{
    const auto stage = Stage({"MotionAPI"});
    REQUIRE(ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {"GeomModelAPI"})})).authored_any);

    const auto rejected = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {"UnknownAPI"})}));
    CHECK_FALSE(rejected.authored_any);
    CHECK(rejected.authored.empty());
    CHECK(Applied(stage) == Tokens({"GeomModelAPI"}));

    REQUIRE(ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {})})).authored_any);
    CHECK(Authored(stage).IsExplicit());
    CHECK(Applied(stage).empty()); // weaker MotionAPI is explicitly blocked

    std::vector<ApiSchemaListOperation> snapshot;
    REQUIRE(ApiSchemaDispatcher::ReadAuthoredApiSchemas(
        stage->GetSessionLayer()->GetPrimAtPath(pxr::SdfPath("/Root")), snapshot));
    REQUIRE(snapshot.size() == 1);
    CHECK(snapshot[0].type() == API_SCHEMA_LIST_OP_EXPLICIT);
    CHECK(snapshot[0].schemas().empty());

    REQUIRE(ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {})})).authored_any);
    CHECK_FALSE(Authored(stage).IsExplicit());
    CHECK(Applied(stage) == Tokens({"MotionAPI"})); // back in non-explicit mode
}

TEST_CASE("api schemas: operations execute in order and explicit mode clears other buckets")
{
    const auto stage = Stage({"MotionAPI"});
    auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"GeomModelAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_APPENDED, {"CollectionAPI:parts"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {"MaterialBindingAPI"})}));
    REQUIRE(result.authored_any);
    CHECK(result.authored.size() == 3);
    CHECK(Applied(stage) == Tokens({"MaterialBindingAPI"}));
    CHECK(Authored(stage).GetPrependedItems().empty());
    CHECK(Authored(stage).GetAppendedItems().empty());

    result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"CollectionAPI:first"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"CollectionAPI:second"})}));
    REQUIRE(result.authored_any);
    CHECK(Applied(stage) == Tokens({"CollectionAPI:second", "MotionAPI"}));
}

TEST_CASE("api schemas: deleting and ordering unavailable or incompatible schemas stays possible")
{
    const auto stage = Stage({"UnavailableAPI", "VisibilityAPI", "GeomModelAPI"}, "");
    const auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_DELETED, {"UnavailableAPI", "VisibilityAPI"}),
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_ORDERED, {"GeomModelAPI", "UnavailableAPI"})}));
    REQUIRE(result.authored_any);
    CHECK(result.failed.empty());
    CHECK(Applied(stage) == Tokens({"GeomModelAPI"}));
    CHECK(Authored(stage).GetDeletedItems() == Tokens({"UnavailableAPI", "VisibilityAPI"}));
}

TEST_CASE("api schemas: missing and invalid prim paths produce indexed errors without creating specs")
{
    const auto stage = Stage();
    for (const char* path : {"", "/", "Root", "/Missing", "/Root.attr", "/Root{v=x}"})
    {
        CAPTURE(path);
        const auto result = ApiSchemaDispatcher::Author(stage, Request({
            MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"MotionAPI", "GeomModelAPI"}),
            MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {})}, path));
        CHECK_FALSE(result.authored_any);
        REQUIRE(result.failed.size() == 3);
        for (const auto& error : result.failed) CHECK(error.reason() == API_SCHEMA_FAILURE_PRIM_NOT_FOUND);
        CHECK(result.failed[2].operation_index() == 1);
        CHECK_FALSE(result.failed[2].has_schema_index());
        CHECK(stage->GetSessionLayer()->IsEmpty());
    }
}

TEST_CASE("api schemas: inactive prims, undefined overs, instance proxies and prototypes are rejected")
{
    const auto stage = Stage();
    stage->SetEditTarget(pxr::UsdEditTarget(stage->GetRootLayer()));
    std::string path;
    ApiSchemaFailureReason reason = API_SCHEMA_FAILURE_PRIM_NOT_EDITABLE;
    SUBCASE("inactive")
    {
        stage->GetPrimAtPath(pxr::SdfPath("/Root")).SetActive(false);
        path = "/Root";
    }
    SUBCASE("undefined over")
    {
        stage->OverridePrim(pxr::SdfPath("/Over"));
        path = "/Over";
        reason = API_SCHEMA_FAILURE_PRIM_NOT_FOUND;
    }
    SUBCASE("instance proxy or prototype")
    {
        stage->DefinePrim(pxr::SdfPath("/Source"), pxr::TfToken("Xform"));
        stage->DefinePrim(pxr::SdfPath("/Source/Child"), pxr::TfToken("Xform"));
        auto instance = stage->DefinePrim(pxr::SdfPath("/Instance"));
        REQUIRE(instance.GetReferences().AddInternalReference(pxr::SdfPath("/Source")));
        REQUIRE(instance.SetInstanceable(true));
        REQUIRE(instance.IsInstance());
        SUBCASE("proxy") { path = "/Instance/Child"; }
        SUBCASE("prototype") { path = instance.GetPrototype().GetPath().GetString(); }
    }
    stage->SetEditTarget(pxr::UsdEditTarget(stage->GetSessionLayer()));
    const auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"MotionAPI"})}, path));
    CHECK_FALSE(result.authored_any);
    REQUIRE(result.failed.size() == 1);
    CHECK(result.failed[0].reason() == reason);
    CHECK(stage->GetSessionLayer()->IsEmpty());
}

TEST_CASE("api schemas: read-only targets and wholly failed requests preserve all prior opinions")
{
    const auto stage = Stage();
    auto result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {"UnknownAPI"})}));
    CHECK_FALSE(result.authored_any);
    CHECK(stage->GetSessionLayer()->IsEmpty());
    REQUIRE(ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_PREPENDED, {"GeomModelAPI"})})).authored_any);
    const auto before = Authored(stage);
    stage->GetSessionLayer()->SetPermissionToEdit(false);
    result = ApiSchemaDispatcher::Author(stage, Request({
        MakeApiSchemaListOperation(API_SCHEMA_LIST_OP_EXPLICIT, {"MotionAPI", "CollectionAPI:parts"})}));
    stage->GetSessionLayer()->SetPermissionToEdit(true);
    CHECK_FALSE(result.authored_any);
    REQUIRE(result.failed.size() == 2);
    for (const auto& error : result.failed) CHECK(error.reason() == API_SCHEMA_FAILURE_NOT_AUTHORABLE);
    CHECK(Authored(stage) == before);
    CHECK(Applied(stage) == Tokens({"GeomModelAPI"}));

    const auto empty = ApiSchemaDispatcher::Author(stage, Request({}));
    CHECK_FALSE(empty.authored_any);
    CHECK(empty.failed.empty());
    CHECK(Authored(stage) == before);
}

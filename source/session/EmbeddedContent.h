// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cmath>
#include <google/protobuf/message.h>
#include <google/protobuf/unknown_field_set.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/layerUtils.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/attributeSpec.h>
#include "CollaborationContract.h"
#include "StageCatalog.h"
#ifdef GetMessage
#undef GetMessage
#endif

namespace idtx::session {
// Embedded values are data only and bounded; the legacy USD codec retains its
// existing numeric semantics. Traverse nested messages before any authoring.
inline bool BoundedNumbers(const google::protobuf::Message& message) {
    const auto* descriptor = message.GetDescriptor();
    const auto* reflection = message.GetReflection();
    if (reflection->GetUnknownFields(message).field_count() != 0) return false;
    for (int i = 0; i < descriptor->field_count(); ++i) {
        const auto* field = descriptor->field(i);
        const int count = field->is_repeated() ? reflection->FieldSize(message, field) : 1;
        for (int j = 0; j < count; ++j) {
            if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE) {
                const auto value = field->is_repeated() ? reflection->GetRepeatedDouble(message, field, j)
                                                       : reflection->GetDouble(message, field);
                if (!std::isfinite(value) || std::abs(value) > 1e12) return false;
            } else if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_FLOAT) {
                const auto value = field->is_repeated() ? reflection->GetRepeatedFloat(message, field, j)
                                                       : reflection->GetFloat(message, field);
                if (!std::isfinite(value) || std::abs(value) > 1e12) return false;
            } else if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE
                       && (field->is_repeated() || reflection->HasField(message, field))) {
                const auto& nested = field->is_repeated() ? reflection->GetRepeatedMessage(message, field, j)
                                                          : reflection->GetMessage(message, field);
                if (!BoundedNumbers(nested)) return false;
            }
        }
    }
    return true;
}
inline bool PlainPrimPath(const std::string& text) {
    if (!pxr::SdfPath::IsValidPathString(text)) return false;
    const pxr::SdfPath path(text);
    return path.IsAbsolutePath() && path.IsPrimPath() && !path.ContainsPrimVariantSelection();
}
// Check the Sdf layer before opening a composed stage: otherwise references
// could load external data before an eligibility decision has been made.
inline std::string EmbeddedLayerEligibility(const pxr::SdfLayerHandle& layer) {
    if (!layer) return "stage_open_failed";
    if (!layer->GetSubLayerPaths().empty() || !layer->GetCompositionAssetDependencies().empty())
        return "composition_not_allowed";
    const auto root = layer->GetPrimAtPath(pxr::SdfPath("/World"));
    if (!root || root->GetTypeName() != pxr::TfToken("Xform") || !root->GetActive())
        return "collaboration_root_required";
    static const std::set<std::string> types = {"Xform","Cube","Sphere","Cone","Cylinder","Capsule","Plane"};
    std::string error;
    CollaborationContract profile;
    layer->Traverse(pxr::SdfPath::AbsoluteRootPath(),[&](const pxr::SdfPath& path) {
        if (!error.empty()) return;
        if (path.IsPrimVariantSelectionPath() || path.ContainsPrimVariantSelection()) { error="variants_not_allowed"; return; }
        if (path.IsPrimPath()) {
            const auto prim = layer->GetPrimAtPath(path);
            if (!prim) return;
            if (!path.HasPrefix(pxr::SdfPath("/World"))) { error="outside_collaboration_root"; return; }
            if (!types.contains(prim->GetTypeName().GetString())) { error="schema_not_allowed"; return; }
            for (const char* field : {"references","payload","inheritPaths","specializes","variantSetNames","variantSelection","customData"})
                if (prim->HasInfo(pxr::TfToken(field))) { error="composition_not_allowed"; return; }
        } else if (path.IsPropertyPath()) {
            const auto attribute = layer->GetAttributeAtPath(path);
            if (!attribute) { error="relationships_not_allowed"; return; }
            const auto name = path.GetName();
            if (!profile.PropertyAllowed(name) && name != "xformOpOrder" && !name.starts_with("xformOp:")) {
                error="property_not_allowed"; return;
            }
            if (attribute->GetTypeName().GetScalarType().GetAsToken() == pxr::TfToken("asset")
                || attribute->HasInfo(pxr::TfToken("connectionPaths"))) error="asset_not_eligible";
        }
    });
    return error;
}
inline bool EligibleLayer(const pxr::SdfLayerHandle& layer, std::string& reason) {
    reason = EmbeddedLayerEligibility(layer);
    return reason.empty();
}
// A legacy composition cannot be used as a tunnel into ACL-protected managed
// assets. Inspect dependency layers before constructing a composed stage.
inline bool LegacyLayerAllowed(const pxr::SdfLayerHandle& first, const idtx::utils::UsdFileLocator& locator) {
    StageCatalog catalog(locator);
    std::vector<pxr::SdfLayerHandle> pending{first};
    std::set<std::string> seen;
    while(!pending.empty()) {
        const auto layer=pending.back(); pending.pop_back();
        if(!layer || !seen.insert(layer->GetIdentifier()).second) continue;
        if(seen.size()>1024) return false;
        std::string relative;
        if(locator.ToUploadsRelative(layer->GetRealPath(),relative)==idtx::utils::UsdFileLocator::Status::Ok
            && !catalog.Allowed(relative,"","read")) return false;
        for(const auto& asset:layer->GetCompositionAssetDependencies()) {
            const auto path=pxr::SdfComputeAssetPathRelativeToLayer(layer,asset);
            if(locator.ToUploadsRelative(path,relative)==idtx::utils::UsdFileLocator::Status::Ok
                && !catalog.Allowed(relative,"","read")) return false;
            if(const auto dependency=pxr::SdfLayer::FindOrOpen(path)) pending.push_back(dependency);
        }
    }
    return true;
}
}

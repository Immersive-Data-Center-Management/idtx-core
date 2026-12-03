/**
 * @file StageCommitter.cpp
 * @brief Implementation of the session-layer -> original-file commit.
 */
#include "StageCommitter.h"

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <system_error>
#include <utility>
#include <vector>

#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/listOp.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/zipFile.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primTypeInfo.h>
#include <pxr/usd/usd/tokens.h>
#include <pxr/usd/usdUtils/flattenLayerStack.h>

#include "ReferencePathResolver.h"

namespace fs = std::filesystem;

namespace idtx
{
namespace session
{

namespace
{

/// RAII guard that recursively removes a directory on destruction.
struct TempDirGuard
{
    fs::path path;
    explicit TempDirGuard(fs::path p) : path(std::move(p)) {}
    ~TempDirGuard()
    {
        if (path.empty()) return;
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool HasExtension(const std::string& path, const char* ext)
{
    std::string lower;
    lower.reserve(path.size());
    for (char c : path) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return lower.ends_with(ext);
}

// Fold the session's soft deletes into @p merged: a prim the session marked
// `active=false` is a delete request, so the prim (and its subtree) is removed
// from the flattened layer before it is written back to the original file.
//
// The delete set is derived from the session layer itself (every prim spec with
// an authored active=false), not from in-memory state, so it is correct after a
// server restart that resumed the sidecar. We deliberately key off the session
// layer rather than "every inactive prim in @p merged": a prim the *source*
// file legitimately shipped inactive must survive the commit untouched.
//
// Covers both a root-authored prim (its session over carries active=false) and
// a prim created-then-deleted this session (its session def carries
// active=false); in both cases the flattened result holds the prim and we drop
// it here. SetActive() already rejected prims defined across references/payloads
// or in sublayers, so a path reaching here is always local to the flattened
// root and safe to remove.
void RemoveSoftDeletedPrims(const pxr::UsdStageRefPtr& stage,
                            const pxr::SdfLayerRefPtr& merged)
{
    if (!stage || !merged) return;
    const pxr::SdfLayerHandle session_layer = stage->GetSessionLayer();
    if (!session_layer) return;

    std::vector<pxr::SdfPath> deleted;
    session_layer->Traverse(
        pxr::SdfPath::AbsoluteRootPath(),
        [&](const pxr::SdfPath& p)
        {
            if (!p.IsPrimPath()) return;
            const pxr::SdfPrimSpecHandle spec = session_layer->GetPrimAtPath(p);
            if (spec && spec->HasActive() && !spec->GetActive()) deleted.push_back(p);
        });

    for (const pxr::SdfPath& path : deleted)
    {
        const pxr::SdfPrimSpecHandle spec = merged->GetPrimAtPath(path);
        if (!spec) continue; // already removed as part of a deleted ancestor
        const pxr::SdfPath parent_path = path.GetParentPath();
        const pxr::SdfPrimSpecHandle parent =
            parent_path == pxr::SdfPath::AbsoluteRootPath()
                ? merged->GetPseudoRoot()
                : merged->GetPrimAtPath(parent_path);
        if (parent) parent->RemoveNameChild(spec);
    }
}

// UsdUtilsFlattenLayerStack converts legacy "add" to "append" and drops
// "reorder". Restore apiSchemas for prims edited by the session so committing
// the newly supported operations preserves their effect. Keep exact list ops
// whenever representable (in particular, a single opinion is copied verbatim).
// Multiple non-explicit legacy opinions are not closed under composition; in
// that case freeze only the composed, directly authored schema assignments.
// GetAppliedSchemas() would also bake built-in/auto-applied schema expansions.
bool PreserveApiSchemaListEdits(const pxr::UsdStageRefPtr& stage,
                                const pxr::SdfLayerRefPtr& merged,
                                std::string& error)
{
    const auto session_layer = stage->GetSessionLayer();
    if (!session_layer) return true;
    const auto layers = stage->GetLayerStack(); // strong to weak, including session
    bool ok = true;
    session_layer->Traverse(pxr::SdfPath::AbsoluteRootPath(), [&](const pxr::SdfPath& path)
    {
        if (!ok || !path.IsPrimPath()) return;
        const auto session_spec = session_layer->GetPrimAtPath(path);
        if (!session_spec || !session_spec->HasInfo(pxr::UsdTokens->apiSchemas)) return;
        const auto dest = merged->GetPrimAtPath(path);
        if (!dest) return; // already removed by a committed soft delete

        pxr::SdfTokenListOp combined;
        for (auto it = layers.rbegin(); it != layers.rend(); ++it)
        {
            const auto spec = (*it)->GetPrimAtPath(path);
            if (!spec || !spec->HasInfo(pxr::UsdTokens->apiSchemas)) continue;
            const auto value = spec->GetInfo(pxr::UsdTokens->apiSchemas);
            if (!value.IsHolding<pxr::SdfTokenListOp>())
            {
                error = "Invalid apiSchemas metadata at " + path.GetString();
                ok = false;
                return;
            }
            const auto& stronger = value.UncheckedGet<pxr::SdfTokenListOp>();
            if (!combined.HasKeys() || stronger.IsExplicit()) combined = stronger;
            else if (!stronger.HasKeys()) continue;
            else if (combined.IsExplicit())
            {
                auto items = combined.GetExplicitItems();
                stronger.ApplyOperations(&items);
                combined.SetExplicitItems(items);
            }
            else if (const auto composed = stronger.ApplyOperations(combined)) combined = *composed;
            else
            {
                const auto prim = stage->GetPrimAtPath(path);
                if (!prim)
                {
                    error = "Cannot resolve API-schema list edits at " + path.GetString();
                    ok = false;
                    return;
                }
                combined.SetExplicitItems(prim.GetPrimTypeInfo().GetAppliedAPISchemas());
                break; // resolved across the whole prim stack, including stronger opinions
            }
        }
        dest->SetInfo(pxr::UsdTokens->apiSchemas, pxr::VtValue(combined));
    });
    return ok;
}

} // namespace

// Build the asset-path resolver passed to UsdUtilsFlattenLayerStack. USD's
// default resolver absolutizes every layer-relative asset path (it cannot know
// where the flattened layer will be written), which would bake server
// filesystem paths into the committed file. Since we know the committed file's
// directory @p dest_dir, we re-express an absolute result as a clean, portable
// layer-relative path (`./...` or `../...`) via the same anchoring helper the
// live-sync resolver uses — but ONLY for assets that resolve under the uploads
// root @p uploads_root, i.e. the server-hosted files a client can actually
// fetch. Everything else is left exactly as the default produced it:
//
//   * Non-absolute results (URIs, USD search paths, package-internal references)
//     fall through unchanged.
//   * An absolute path OUTSIDE the uploads root (e.g. /mnt/library/tex.png, or a
//     path on another drive) is kept verbatim rather than rewritten into a
//     brittle `../../mnt/library/tex.png` traversal — a client cannot fetch it
//     either way, and the relative form would silently break if the uploads
//     directory moved. This also covers sidecar-authored absolute paths (which
//     resolve under the uploads root) without any special case.
static pxr::UsdUtilsResolveAssetPathFn MakeRootRelativeResolver(const fs::path& dest_dir,
                                                                const fs::path& uploads_root)
{
    return [dest_dir, uploads_root](const pxr::SdfLayerHandle& sourceLayer,
                                    const std::string& assetPath) -> std::string
    {
        const std::string def =
            pxr::UsdUtilsFlattenLayerStackResolveAssetPath(sourceLayer, assetPath);
        const fs::path def_path(def);
        if (!def_path.is_absolute()) return def; // URI / search path / package-internal

        // Only re-anchor server-hosted assets under the uploads root; any other
        // absolute path is left untouched (see the note above).
        if (!ReferencePathResolver::IsUnderRoot(def_path, uploads_root)) return def;

        const std::string rel = ReferencePathResolver::ToAnchoredRelative(def_path, dest_dir);
        return rel.empty() ? def : rel; // "" => no relative relation: keep absolute
    };
}


bool StageCommitter::Commit(const pxr::UsdStageRefPtr& stage,
                            const std::string& original_path,
                            const fs::path& uploads_root,
                            std::string& out_error)
{
    if (!stage)
    {
        out_error = "null stage";
        return false;
    }
    if (HasExtension(original_path, ".usdz"))
        return CommitUsdz(stage, original_path, uploads_root, out_error);
    return CommitFlat(stage, original_path, uploads_root, out_error);
}

bool StageCommitter::CommitFlat(const pxr::UsdStageRefPtr& stage,
                                const std::string& original_path,
                                const fs::path& uploads_root,
                                std::string& out_error)
{
    // Merge the composed layer stack (sidecar session layer over the root
    // layer stack) into a single layer, preserving all composition arcs. The
    // custom resolver re-anchors asset paths to the committed file's directory
    // instead of absolutizing them (USD's default).
    const fs::path dst(original_path);
    pxr::SdfLayerRefPtr merged =
        pxr::UsdUtilsFlattenLayerStack(stage, MakeRootRelativeResolver(dst.parent_path(), uploads_root));
    if (!merged)
    {
        out_error = "UsdUtilsFlattenLayerStack returned null";
        return false;
    }

    // Fold the session's soft deletes in: a prim marked active=false is removed
    // from the flattened layer so it does not survive into the committed file.
    RemoveSoftDeletedPrims(stage, merged);
    if (!PreserveApiSchemaListEdits(stage, merged, out_error)) return false;

    // Write to a temp sibling first, then atomically rename over the original
    // so a failed/partial export can never truncate the source file. Preserve
    // the original extension so the on-disk encoding (.usda vs .usdc) is kept.
    const fs::path tmp = dst.parent_path() /
        ("." + dst.stem().string() + "_idtx_commit" + dst.extension().string());

    std::error_code ec;
    fs::remove(tmp, ec); // best-effort pre-clean

    if (!merged->Export(tmp.string()))
    {
        out_error = "SdfLayer::Export failed for '" + tmp.string() + "'";
        std::error_code rmec;
        fs::remove(tmp, rmec);
        return false;
    }

    fs::rename(tmp, dst, ec);
    if (ec)
    {
        out_error = "atomic rename '" + tmp.string() + "' -> '" + dst.string()
                  + "' failed: " + ec.message();
        std::error_code rmec;
        fs::remove(tmp, rmec);
        return false;
    }

    IDTX_LOG(IDTX_INFO, "Committed session overrides into '{}'.", original_path);
    return true;
}

bool StageCommitter::CommitUsdz(const pxr::UsdStageRefPtr& stage,
                                const std::string& original_path,
                                const fs::path& uploads_root,
                                std::string& out_error)
{
    // External (non-package) references are re-anchored relative to the usdz
    // package's directory; package-internal paths fall through unchanged.
    pxr::SdfLayerRefPtr merged = pxr::UsdUtilsFlattenLayerStack(
        stage, MakeRootRelativeResolver(fs::path(original_path).parent_path(), uploads_root));
    if (!merged)
    {
        out_error = "UsdUtilsFlattenLayerStack returned null";
        return false;
    }

    RemoveSoftDeletedPrims(stage, merged);
    if (!PreserveApiSchemaListEdits(stage, merged, out_error)) return false;

    const fs::path dst(original_path);
    const fs::path tmpDir = dst.parent_path() /
        ("." + dst.stem().string() + "_idtx_commit_tmp");

    std::error_code ec;
    fs::remove_all(tmpDir, ec); // best-effort
    fs::create_directories(tmpDir, ec);
    if (ec && !fs::exists(tmpDir))
    {
        out_error = "could not create temp dir '" + tmpDir.string() + "': " + ec.message();
        return false;
    }
    TempDirGuard guard(tmpDir);

    // 1) Extract the source package, preserving entry order. Per the usdz
    //    spec the first entry is the default root layer.
    std::vector<std::string> fileOrder;
    {
        pxr::SdfZipFile zip = pxr::SdfZipFile::Open(original_path);
        if (!zip)
        {
            out_error = "cannot open usdz package '" + original_path + "'";
            return false;
        }
        for (auto it = zip.begin(); it != zip.end(); ++it)
        {
            const std::string name = *it;
            const pxr::SdfZipFile::FileInfo info = it.GetFileInfo();
            if (info.compressionMethod != 0)
            {
                out_error = "compressed entry '" + name + "' in usdz; cannot re-package";
                return false;
            }
            const char* dataPtr = it.GetFile();
            const std::size_t dataSize = info.size;
            if (!dataPtr && dataSize > 0)
            {
                out_error = "could not read entry '" + name + "' from usdz";
                return false;
            }
            const fs::path outFile = tmpDir / name;
            fs::create_directories(outFile.parent_path(), ec);
            std::ofstream ofs(outFile, std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                out_error = "could not open '" + outFile.string() + "' for writing";
                return false;
            }
            if (dataSize > 0)
                ofs.write(dataPtr, static_cast<std::streamsize>(dataSize));
            fileOrder.push_back(name);
        }
    }
    if (fileOrder.empty())
    {
        out_error = "usdz package '" + original_path + "' is empty";
        return false;
    }

    // 2) Replace the root layer entry (first) with the merged layer. Export via
    //    SdfLayer::Export (NOT UsdStage::Export) so package-internal relative
    //    asset paths (e.g. "0/texture.png") are preserved verbatim; keep the
    //    original root-entry filename so its encoding (.usda/.usdc) is kept.
    const std::string& rootName = fileOrder.front();
    const fs::path rootPath = tmpDir / rootName;
    fs::remove(rootPath, ec); // ensure writable
    if (!merged->Export(rootPath.string()))
    {
        out_error = "failed to export merged root layer to '" + rootPath.string() + "'";
        return false;
    }

    // 3) Re-zip every entry (root layer first) into a temp package, then
    //    atomically rename over the original.
    const fs::path tmpPkg = dst.parent_path() /
        ("." + dst.stem().string() + "_idtx_commit.usdz");
    fs::remove(tmpPkg, ec);
    {
        pxr::SdfZipFileWriter writer = pxr::SdfZipFileWriter::CreateNew(tmpPkg.string());
        if (!writer)
        {
            out_error = "could not create usdz '" + tmpPkg.string() + "'";
            return false;
        }
        for (const std::string& name : fileOrder)
        {
            const fs::path absPath = tmpDir / name;
            if (writer.AddFile(absPath.string(), name).empty())
            {
                out_error = "failed to add '" + name + "' to usdz";
                writer.Discard();
                std::error_code rmec;
                fs::remove(tmpPkg, rmec);
                return false;
            }
        }
        if (!writer.Save())
        {
            out_error = "failed to save usdz '" + tmpPkg.string() + "'";
            std::error_code rmec;
            fs::remove(tmpPkg, rmec);
            return false;
        }
    }

    fs::rename(tmpPkg, dst, ec);
    if (ec)
    {
        out_error = "atomic rename '" + tmpPkg.string() + "' -> '" + dst.string()
                  + "' failed: " + ec.message();
        std::error_code rmec;
        fs::remove(tmpPkg, rmec);
        return false;
    }

    IDTX_LOG(IDTX_INFO, "Committed session overrides into usdz '{}'.", original_path);
    return true;
}

} // namespace session
} // namespace idtx

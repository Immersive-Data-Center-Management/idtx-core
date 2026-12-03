[![REUSE status](https://api.reuse.software/badge/github.com/Immersive-Data-Center-Management/idtx-core)](https://api.reuse.software/info/github.com/Immersive-Data-Center-Management/idtx-core)

# IDTX Core

## About this project

Central component for immersive, multi-user interaction with Immersive Digital Twin Experience applications. This backend server enables the following use-cases in the context of the **IDTX Toolbox**

1. Serving USD files for download and import into other DCC tools like Godot. The `IDTX-Flow` add-on for Godot fully integrates this backend if remote USD import is used.
Other tools like the Asset Administration Shell can store stable urls to the hosted USD files to reference 3D asset data for the digital twins.

2. Serving USD files for multi-user concurrent authoring. 

3. Providing a multi-user collaboration runtime for immersive digital twin centered experiences

> Please note: At the current state of implementation only the use-case 1 is fully supported. The use-case 2 and 3 are WIP.

## Requirements and Setup

After check-out of the project the local build is setup to run SCons python scripts to donwload and build the required dependencies as well as the final binary. The following components are required to be installed before running the build scripts:

### All Operating Systems

- **Python3**, once installed use `pip` to install `scons`, `jinja2` and `pyside6`
- **Godot4.5**, to be able to test the plugin within a Godot project. The Godot version need to match the version of the [C++ bindings](https://github.com/godotengine/godot-cpp) used as a dependency.

### Windows

- **C++ Buildtools** - MS Visual Studio Build tools
- **CMake** - usually part of the MS Visual Studio Build tools

### MacOS

 - **C++ Buildtools** - The full Xcode IDE is required because OpenUSD's build script uses xcodebuild for codesigning,
 - **CMake** - use `brew install cmake` for example.

 Once all required software and tools are installed and configured the plugin can be build with the following command, executed at the root folder of this repository.

```bash
checked_out_repo_dir $>scons
```

> Please be patient, as the first initial build will download and compile openUSD from source. Depending on the used hardware this may take up to 40 minutes or more.

## Running the backend

Once the binary has been compiled the backend server can be started in the `bin/` folder. As the server uses an OIDC complient IDP to enable OAuth2.0 JWT authentication the corresponding configuration is required to be provided as environment variables. On local builds this can be achieved by putting a `.env` file next to the executable in the `bin/` folder with the following contents:

```env
OIDC_WELLKNOWN_URL=<usually something like: https://my-idp-server.com/.well-known/openid-configuration>
OIDC_AUDIENCES=

OAUTH_TOKEN_URL=<usually something like: https://my-idp-server.com/openid-connect/token>
OAUTH_CLIENT_ID=
```

For local testing without authentication, set `IDTX_INSECURE_DISABLE_AUTH=true` or `1`. When authentication is disabled, `OIDC_WELLKNOWN_URL` and `OIDC_AUDIENCES` are not required. Authentication remains enabled by default; do not set this insecure option in production.
This development bypass supports legacy sessions only. Managed stages and sessions
using the `embedded-v1` profile require a verified, unexpired bearer token.

The default port of the server is `8080`. The `.env` setting `SERVER_PORT=<other port>` allows to override this default setting.

### Building and Running the Containerized Version

To build and run the backend within a container, the `Dockerfile` of the repository can be used to build the image using a container runtime like Docker. Once build, run the image. The image exposes the port `8080`. When running the container version ensure the afforementioned environment is passed into the container.

To run the prebuilt `0.7.0-studio` image with `bin/.env` and local upload/session
folders, see [Run the studio container locally](docs/run-studio-locally.md).

## Build and Run Tests

The project uses `doctests` to run automated tests for the server functionality. To build the test runner execute:
```bash
checked_out_repo_dir $>scons tests=1
```

In addition to the `idtx-core` executable this will generate the `idtx-core-tests` executable in the `./bin` folder. Run this executable will execute all defined tests contained in the `tests/` folder.

### Load testing the websocket protocol

`tools/ws_load.py` simulates clients of a collaborative session against a running server and reports latency, rejections, `server_seq` ordering and convergence. See [tools/README.md](tools/README.md) for setup and usage.

### Current Available Endpoints

The opt-in `embedded-v1` collaboration profile adds managed stages, authenticated
memberships, constrained scene authoring, runtime presence and persistent workspace
checkpoints. See the [implementation analysis and API contract](docs/embedded-collaboration-contract.md),
the [protocol discovery reference](docs/protocol-discovery.md),
and [runtime presence protocol](docs/runtime-presence-v1.md) for usage, compatibility,
durability guarantees and supported limits. Session creation defaults to `profile: "legacy"`.
Both profiles use the existing session infrastructure; `mode` (such as
`collaborative_runtime`), `profile`, membership features/permissions and persistence
policy are separate settings.

| Path                               | Authentication | Methods | Description |
|------------------------------------|----------------|---------|-------------|
| `/api/v1/auth/login`               | No             | POST    | Expects a username and password to authenticate against the provided IDP and hand out a JWT to be used for endpoints requiring authentication. |
| `/api/v1/health`                   | No             | GET     | Health check endpoint |
| `/api/v1/files`                    | Yes            | GET     | Returns a list of files available in the servers `uploads` folder as JSON response |
| `/api/v1/assets`                   | Yes            | GET     | Recursively lists USD files in `uploads/assets` with names, stage metrics and reference paths. Optional `anchor_path` makes paths stage-relative. |
| `/api/v1/download/<path>`          | Yes            | HEAD    | Return 200 if a valid file exists at the given path. |
| `/api/v1/download/<path>`          | Yes            | GET     | Returns the contents of the file addressed by `<path>` |
| `/api/v1/upload`                   | Yes            | POST    | Upload a USD file (`.usd`, `.usda`, `.usdc`, `.usdz`). See below. |
| `/api/v1/thumbnail/<path>`         | Yes            | HEAD    | Return 200 if a thumbnail image has been generated for the USD file at `<path>`. |
| `/api/v1/thumbnail/<path>`         | Yes            | GET     | Returns the thumbnail image (PNG) generated for the USD file at `<path>`. |
| `/api/v1/protocol`                | Yes            | GET     | Discover supported profiles, modes, features, operations and limits. Add `?session_id=<id>` to include that session's descriptor and the caller's permissions. |
| `/api/v1/stages`                  | Yes            | GET     | List accessible stages with stable managed IDs, revisions, permissions and eligibility. Supports `eligible`, `name_contains`, `offset` and `limit` filters/pagination. |
| `/api/v1/stages`                  | Yes            | POST    | Create a managed empty `/World` stage with an owner and optional ACL. Requires `name` and an `idempotency_key` (or `Idempotency-Key` header). |
| `/api/v1/sessions`                | Yes            | GET     | List sessions visible to the caller, including each session's `mode` and `profile`. Optional `?mode=<mode>` filters the list. |
| `/api/v1/sessions`                | Yes            | POST    | Create a session from `usd_file` or `stage_id`. Accepts `mode`, `profile`, `persistence_policy` and `auto_commit`; see the flow below for `embedded-v1`. File paths are returned in canonical form (decoded, without `./` or repeated `/`). |
| `/api/v1/sessions/<id>`           | Yes            | GET     | Retrieve the session descriptor, including its profile, revisions and persistence state. Optional `?mode=<mode>` verifies the stored mode. |
| `/api/v1/sessions/<id>/join`      | Yes            | POST    | Admit an `embedded-v1` member after checking profile, mode, features, role and permissions. Returns membership/client IDs, expiry and an authorized WebSocket URL. |
| `/api/v1/sessions/<id>/memberships/<member>` | Yes | DELETE | Revoke an `embedded-v1` membership. Requires membership ownership and read permission, or session management permission. |
| `/api/v1/sessions/<id>/checkpoint` | Yes           | POST    | Save a durable checkpoint of a `persistent_workspace` session without publishing to the source USD file. Requires management permission for `embedded-v1`. |
| `/api/v1/sessions/<id>/commit`    | Yes            | POST    | Publish session overrides to the source USD file. `embedded-v1` requires management permission, `base_revision` and an idempotency key. |
| `/api/v1/sessions/<id>/operations/<operation>` | Yes | GET  | Retrieve the retained status of a checkpoint or publish operation. Requires management permission for `embedded-v1`. |
| `/api/v1/sessions/<id>/memberships/<member>/requests/<request>` | Yes | GET | Look up retained `embedded-v1` mutation evidence for the caller's membership and request ID. A missing receipt leaves the outcome unknown. |
| `/api/v1/sessions/<id>`           | Yes            | DELETE  | End the session and disconnect its clients. Requires management permission for `embedded-v1`. |
| `/ws`                           | Yes            | GET (WebSocket upgrade) | Exchange binary protobuf scene messages. `embedded-v1` requires prior REST admission and also uses JSON text frames for collaboration metadata and negotiated presence. |

Authentication above assumes JWT validation is enabled. Session and stage ACLs
add permission checks for `embedded-v1`; disabling authentication does not bypass
those checks.

#### Listing USD assets

`GET /api/v1/assets` lists `.usd`, `.usda`, `.usdc` and `.usdz` files in
`uploads/assets/` and its subfolders:

```json
{
  "assets": [
    {
      "name": "chair",
      "up_axis": "Z",
      "meters_per_unit": 0.01,
      "path": "/assets/somefolder/chair.usdz"
    }
  ]
}
```

`name` is the filename without its extension. Stage metrics use USD's effective
values, including its fallback up axis (normally `Y`) and `0.01` meters per unit
when not authored. Paths use `/` separators and are rooted at the server's uploads
folder, so they can be passed as server payload/reference paths.
The filesystem location follows `IDTX_UPLOADS_ROOT` (a native relative or absolute
path); API paths use `/` consistently on macOS, Windows and in containers.

With `GET /api/v1/assets?anchor_path=/worlds/my_world.usda`, the example asset's
`path` becomes `../assets/somefolder/chair.usdz`. The anchor names a stage, and
paths are relative to its **containing directory**. Same-directory or descendant
paths begin with `./` so USD treats them as anchored references. The anchor may
start with `/` or be uploads-relative and need not exist yet. Invalid anchor
paths return `400`; symlinks escaping the uploads root return `403`.

The `name_contains` and `extension` filters work as on `/api/v1/files`
(e.g. `?name_contains=chair&extension=usdz`). A missing or empty assets directory
returns `{"assets": []}`. Invalid/unreadable USD files and files the caller cannot
read are omitted.

#### Uploading USD files

The upload endpoint accepts a `multipart/form-data` body with the following parts:

| Part        | Required | Description |
|-------------|----------|-------------|
| `file`      | yes      | Binary payload of the USD file. |
| `path`      | no       | Target directory *relative* to the server's `uploads/` root. May be empty (uploads to the root) or nested (e.g. `scenes/props`). |
| `filename`  | no       | Explicit filename; overrides the filename in the `file` part's `Content-Disposition`. Must end with `.usd`, `.usda`, `.usdc` or `.usdz`. |
| `overwrite` | no       | `"true"` to allow overwriting an existing file, defaults to `false`. |

All paths and filenames are strictly validated against directory-traversal (`..`, encoded slashes, absolute paths, symlink escape) before any bytes are written. The uploaded file is streamed to a `.part` temp file first and only atomically renamed into place on success.

Example (curl):

```bash
curl -X POST http://localhost:8080/api/v1/upload \
     -H "Authorization: Bearer $JWT" \
     -F "file=@./cube.usda" \
     -F "path=scenes/props" \
     -F "overwrite=false"
```

Response (`201 Created`):

```json
{
  "filepath":  "scenes/props/cube.usda",
  "filename":  "cube.usda",
  "directory": "scenes/props",
  "size":      12345,
  "thumbnail": {
    "status": "queued",
    "path":   "scenes/props/thumbs/cube.png",
    "error":  ""
  }
}
```

Error responses share the common `{ "error": "<code>", "message": "<text>" }` shape:

| Status | `error`             | Meaning |
|--------|---------------------|---------|
| 400    | `invalid_request`   | Missing part, bad filename, non-USD extension, invalid encoding. |
| 403    | `forbidden_path`    | Resolved path is outside the uploads root. |
| 409    | `conflict`          | Target file exists and `overwrite` is not `true`. |
| 413    | `payload_too_large` | Body exceeds `IDTX_UPLOAD_MAX_BYTES` (default 500 MiB). |
| 500    | `internal_error`    | I/O error writing the file or preparing the target directory. |
| 503    | `unavailable`       | `overwrite` is `true` and a commit or another replacing upload was still writing for 30 seconds. Commits and replacing uploads write one at a time; retry later. |

#### Thumbnail generation

After a successful upload the server schedules an *asynchronous* thumbnail-generation job on a small background worker. The response therefore returns quickly with `"thumbnail.status": "queued"`; polling `HEAD /api/v1/thumbnail/<usd_path>` returns `200` once the image is ready.

Thumbnails are stored in a `thumbs/` sub-folder next to the USD file:

```
uploads/
└── scenes/props/
    ├── cube.usda
    └── thumbs/
        └── cube.png
```

The client always addresses the thumbnail by the **USD file path** (`GET /api/v1/thumbnail/scenes/props/cube.usda`) — the server maps it to `<dir>/thumbs/<stem>.<image_ext>` internally, so clients do not need to know the layout.

The default `PlaceholderThumbnailGenerator` produces a small deterministic PNG derived from USD layer metadata. It does not require an OpenUSD build with imaging enabled and works in the minimal container image shipped with this repository. Because the generator is behind an abstract `ThumbnailGenerator` interface (see `source/thumbnails/`), a future Hydra-based renderer can be plugged in without changes to `FileServingController` or the HTTP routes.

Relevant environment variables:

| Variable                   | Default        | Meaning |
|----------------------------|----------------|---------|
| `IDTX_UPLOAD_MAX_BYTES`    | `524288000`    | Maximum accepted upload size in bytes (500 MiB). |
| `IDTX_THUMBNAIL_ENABLED`   | `true`         | Set to `false`/`0` to disable thumbnail generation entirely. |
| `IDTX_THUMBNAIL_SIZE`      | `256`          | Pixel edge length of the generated thumbnail (square). |

#### Creating and joining an `embedded-v1` session

Send `Authorization: Bearer <JWT>` on REST requests and the WebSocket upgrade.
Send `Content-Type: application/json` for the JSON bodies below. The examples use
a runtime participant; an editing client can use the variation described after admission.

1. **Discover capabilities.** Call `GET /api/v1/protocol` and check that
   `profiles` includes `embedded-v1` and the server supports the required features.
   To join an existing session, skip stage/session creation and retrieve
   `GET /api/v1/sessions/<id>` or `GET /api/v1/protocol?session_id=<id>`.
   The session's own `profile` and `mode` determine its admission flow; the global
   capability list only describes what the server supports.

2. **Select or create a managed stage.** List eligible stages with
   `GET /api/v1/stages?eligible=true&offset=0&limit=50`, or send
   `POST /api/v1/stages`:

   ```json
   {
     "name": "Workshop",
     "template": "empty",
     "idempotency_key": "create-workshop-1"
   }
   ```

   Use the returned `stage_id`. Retrying the same stage creation with the same
   key and body returns the same stage. The creator owns it; to admit other
   users, supply an `acl` in the creation body mapping their JWT subjects to
   `read`, `edit`, `manage`, `presence_read` and `presence_publish` grants as needed.
   Sessions inherit the stage's owner and ACL. Existing multipart uploads retain
   their legacy policy; `embedded-v1` requires a managed, eligible stage.

3. **Create the session.** Send `POST /api/v1/sessions`:

   ```json
   {
     "stage_id": "<stage-id>",
     "profile": "embedded-v1",
     "mode": "collaborative_runtime",
     "persistence_policy": "persistent_workspace"
   }
   ```

   The response supplies `session_id`, `profile`, `mode`, permissions, available
   features, revisions and `join_url`. The session descriptor's `ws_url` remains
   `null`; admission returns a separate, member-specific `ws_url`.
   Persistence is independent of mode; use `ephemeral` for a temporary
   session (also the default when `persistence_policy` is omitted).

4. **Obtain a membership.** Send `POST /api/v1/sessions/<id>/join`, using the
   session's stored mode and profile:

   ```json
   {
     "profile": "embedded-v1",
     "mode": "collaborative_runtime",
     "role": "participant",
     "required_features": [
       "canonical_results_v1",
       "snapshot_v1",
       "runtime_presence_v1"
     ]
   }
   ```

   Admission checks the caller's rights and returns `membership_id`, `client_id`,
   `expires_at`, effective permissions, negotiated features and a `ws_url` such as:

   ```text
   /ws?sid=<id>&membership_id=<member>&mode=collaborative_runtime&profile=embedded-v1
   ```

   Runtime participants require `read` and `presence_publish` permission and must
   request `runtime_presence_v1`; receiving other participants' presence also
   requires `presence_read`. For shared editing, create/join with
   `mode: "collaborative_edit"`, `role: "observer"` and omit
   `runtime_presence_v1`. Scene editing follows the `edit` permission independently
   of the role. Runtime observers can request presence with `presence_read`
   permission without publishing a pose.

5. **Open the returned WebSocket URL.** Resolve it against the server using
   `ws://` or `wss://` and authenticate as the same JWT subject that obtained the
   membership. A membership binds to one socket at a time. The server initiates
   the handshake; the client does not need to send a `Handshake` request.

The server sends the following initialization messages on that socket:

| Order | Frame | Client action |
|-------|-------|---------------|
| 1 | JSON text `collaboration.handshake` | Check `profile`, `mode`, membership/client IDs, permissions, negotiated features, `epoch` and participation role. Runtime presence metadata includes the connection `incarnation`. |
| 2 | Optional JSON text `presence.roster` | Initialize the roster when presence was negotiated and the caller has `presence_read`. |
| 3 | Binary protobuf `BaseMessage.handshake` | Read the source `usd_uri`/`usd_path` and verify `profile`, `mode` and membership metadata. Fetch/load the source USD and apply the session snapshot over it. |
| 4 | Binary scene snapshot, ending with `SnapshotComplete` | Apply the replayed content and record its sequence, epoch, source revision and durable watermark. Finish applying/loading the content before enabling scene-dependent actions or authoring. |

Buffer scene frames as needed while loading the source. Live scene broadcasts can
arrive before the queued snapshot; the snapshot supersedes them. Presence messages
are JSON text frames on the same socket and are handled separately from binary
scene messages.

A runtime participant also sends `presence.activate` using the handshake's
`incarnation` and a new publication `generation`, then publishes a valid
`presence.pose`. Participant readiness requires both applied content through
`SnapshotComplete` and an accepted pose reporting `presence_ready: true`. Observer
and inactive roles have no initial-pose requirement. Follow the
[runtime presence protocol](docs/runtime-presence-v1.md) for pose format, heartbeats
and lease renewal. Presence is transient and is excluded from USD edits, checkpoints
and commits.

For a `legacy` session, connect directly to its descriptor's `ws_url`
(`/ws?sid=<id>`); there is no REST membership admission or JSON collaboration
handshake. The current server sets the protobuf `Handshake.profile` for both
profiles. Older servers omit it, so clients supporting the old protocol can treat
a missing REST profile or empty protobuf profile as legacy. Treat unknown profile
values as unsupported.

#### Saving and leaving a session

An acknowledged scene edit has been applied in memory. For a durable workspace
save, a manager calls `POST /api/v1/sessions/<id>/checkpoint`; this requires
`persistence_policy: "persistent_workspace"` and preserves the source USD file.
To publish overrides into the source, call `POST /api/v1/sessions/<id>/commit`:

```json
{
  "base_revision": "<base_revision from the REST session descriptor>",
  "idempotency_key": "publish-workshop-1"
}
```

Both operations return `200` on completion or `202` while pending, with an
`operation_id` and `status_url`. Poll that URL until the operation completes;
HTTP `200` from the status endpoint alone does not mean the operation succeeded.
Use a completed checkpoint's `durable_seq` as the save watermark. For a lost publish
response, reuse the same idempotency key and base revision. A
`409 source_version_conflict` means the source changed; `409 nothing_to_commit`
means there are no overrides to publish. REST `base_revision` is the publication
precondition; the handshake/snapshot revision identifies the currently composed
source and can differ after another writer publishes.

Leave/revoke a membership with
`DELETE /api/v1/sessions/<id>/memberships/<member>`. Ending the whole session uses
`DELETE /api/v1/sessions/<id>` and requires `manage` permission. Leaving a membership
does not publish or delete the session. Persistent workspaces survive empty periods
and server restart; clients reauthenticate and obtain fresh memberships after
restart. `auto_commit` is a separate, explicit choice for publication on teardown.

#### Real-time session protocol

After admission using the appropriate profile flow above, clients exchange binary
`idtxcore.BaseMessage` protobuf scene frames (see `shared/proto_messages/`).
`embedded-v1` additionally uses JSON text frames for collaboration metadata and
negotiated runtime presence.

- **Server-authoritative order.** Every session processes its commands (transform updates, attribute and API-schema edits, joins, commits, reloads) strictly one at a time, in the order the server received them. The resulting order is the same for all clients.
- **`server_seq`.** A per-session version counter, incremented once for every stage change the server applies and for every correction. Stage broadcasts, their Acks and `SnapshotComplete` carry the `server_seq` of the state they describe. The values a client receives never go down, but several messages can share one value (an update's `Ack` and its broadcasts, all frames of a join snapshot), and there can be gaps (corrections sent to other clients). `0` means "no state": it is used by messages that do not reflect state and by Acks of rejected updates (`queue_full`, `session_closing`); clients ignore it for ordering.
- **Base of an update.** On a `TransformUpdate`, `BaseMessage.server_seq` is the base: the highest `server_seq` the client had received and applied when it created the update. The server is authoritative, so an update made on an outdated state is rejected: `stale` if the prim was changed by someone else (another client or a reload) after the base, `invalid_base` if the base is higher than any `server_seq` sent to that client. A client's own earlier updates never make its update stale, so a drag is not rejected by itself; two clients dragging the same prim take turns about once per round trip. A base of `0` is checked like any other value, so a client that does not send a base gets `stale` once someone else has changed the prim.
- **`request_id` and authoritative results.** Set by the client and echoed in the matching response. For `embedded-v1`, mutation IDs must be positive and increase per membership across mutation types; results also carry `origin_membership_id` and `epoch`. On first execution, a transform request receives an `Ack` after any broadcasts it triggered. Legacy transform broadcasts omit the sender; `embedded-v1` sends the canonical transform to the sender too. On a `SnapshotRequest`, the ID is echoed in the `SnapshotComplete` that ends the requested snapshot.
- **Mutation receipts.** An identical duplicate `embedded-v1` mutation returns retained `MutationReceipt` evidence instead of executing again. Its enclosed historical frames must not be applied as new scene deltas. After a lost response, the originating principal can query `/api/v1/sessions/<id>/memberships/<member>/requests/<request>` for retained evidence. A missing receipt leaves the outcome unknown and does not justify retrying a non-idempotent action with a new ID.
- **Ack errors.** `stale` and `invalid_base` (see above; the update was not applied), `apply_failed` (the update could not be applied; the prim is unchanged), `queue_full` (the session's command queue is full; the update was dropped) and `session_closing` (the session is being torn down; the update was dropped). `embedded-v1` also validates membership, edit permission, content policy and mutation IDs; clients must handle those rejections.
- **Corrections.** After `apply_failed` or `queue_full` the server sends the prim's current state to the rejected client only, as a `TransformBroadcast` with a new `server_seq` (the stage does not change). Updates of that prim the client sent before it received the correction are rejected as `stale`, so the correction is what the client ends with. Nothing is sent for a prim that does not exist.
- **Client rules.** Keep the highest `server_seq` received in any message (broadcast, `SnapshotComplete`, `Ack`) once the message has been applied, and send it as the base of every `TransformUpdate`. Do not send updates before `SnapshotComplete`. Show local changes immediately and apply every `TransformBroadcast` (snapshot, live, correction) in arrival order, which is the server order. Acks need no action: after `stale` the newer state has arrived or is on its way, after `apply_failed` or `queue_full` a correction follows, `session_closing` means the session is gone, and `invalid_base` indicates a client bug. With these rules the last message a client receives for a prim carries the server state of that prim. They rely on absolute (last-write-wins) transforms; relative edits would need client-side prediction.
- **Snapshot.** After the `Handshake`, a joining client receives a snapshot of the session's state: one `TransformBroadcast` per prim with session overrides, one `SetPrimApiSchemasBroadcast` per prim with authored API-schema list edits, one `SetPrimAttributesBroadcast` per prim with authored attribute defaults (plus the creation and `active=false` frames of prims the session created or deleted), followed by `SnapshotComplete`, all carrying the same `server_seq` (which can be `0` for a resumed session before any live mutation — such frames are still applied in arrival order). Live broadcasts can arrive before the snapshot; the snapshot frames supersede them. A client can ask for the same snapshot at any time with `SnapshotRequest`; it is taken in the session's command order, and its `SnapshotComplete` echoes the request's `request_id` (it is `0` after a join). A request the session cannot accept is answered with a not-ok `Ack` (`queue_full`, `session_closing`) instead.
- **Attribute authoring.** `SetPrimAttributesRequest` authors a bounded batch of arbitrary typed attribute default values on one prim (scope: default values on active, defined prims; transforms go through `TransformUpdate` and are rejected here). The server validates each attribute, authors the valid subset into the session layer under one `server_seq`, echoes the authored subset to **every** client including the initiator as a `SetPrimAttributesBroadcast` (ordered echoes establish authoritative values — there is no base/staleness check), and sends the initiator one `SetPrimAttributesAck` listing **only** the attributes that failed (empty `failed` = full success; every attribute failed = nothing authored, including transport rejections `queue_full` / `session_closing` / `request_too_large`, which carry `server_seq` `0`). Per-attribute failure reasons are a typed enum (`AttributeFailureReason`). Changing a gprim's dimensions or axis (`size`, `radius`, `height`, `width`, `length`, `axis`) also re-authors its `extent` from the new values, unless the request's own `extent` is authored; the computed extent is part of the echoed subset. Partial success is not semantic atomicity. Attribute-only changes advance the global `server_seq` but are **not** part of the transform-conflict domain, so they never stale an in-flight transform on the same prim. The initiator reconciles the ack against its pending edits and the authoritative broadcast; a missing ack (timeout/disconnect) is an unknown outcome to recover by resnapshot, never a licence to blindly retry.
- **Prim creation and duplication.** `CreatePrimRequest` creates a built-in prim (Cube, Sphere, Cone, Cylinder, Capsule, Plane, Xform) or a reference/payload prim under `parent_path`; the server names it and echoes a `CreatePrimBroadcast` to every client, then acks the initiator. Built-in prims get 1 m based dimensions in the stage's units (`metersPerUnit`): cube edge 1 m; sphere, cylinder and cone 1 m across and 1 m high; capsule 1 m high, 0.5 m across; plane 1 x 1 m. The request's optional `attributes` (same rules as `SetPrimAttributesRequest`) are authored together with the creation and override those defaults; the creation is atomic: if any attribute cannot be authored, nothing is created and the `Ack` reports `invalid_attribute`. The server computes a built-in prim's `extent` from its final dimensions unless the request sets one. The broadcast carries the authored attributes, followed by that computed extent, so it matches what a late joiner's snapshot reports. A client duplicates a prim by reading the source's type or asset, transform and authored attributes and sending them in a `CreatePrimRequest` under any parent.
  In `embedded-v1`, editors can create references and payloads beneath `/World` using `PRIM_TYPE_REF`, `reference_path` and optional `ref_type`. Paths beginning with `/` are uploads-root-relative; `./` and `../` are relative to the session's root-layer directory. The target and its transitive composition dependencies must be readable uploaded assets (including USDZ packages), within the uploads root and outside ACL-protected managed stages. Invalid target paths return `invalid_reference`; ineligible dependencies return `asset_not_eligible`. These creations participate in canonical broadcasts, mutation receipts, snapshots and commits.
- **Layer reload.** When a file the session's stage uses changes on the server (a commit of any session, or an upload replacing it), the server reloads it and sends `LayerReloaded` with the file's `usd_path` and `usd_uri` (built like the `Handshake`'s). `usd_path` is the file's canonical path relative to the uploads root: decoded, without `./` or repeated `/`, and the same whatever spelling a session or a reference used for it. Clients should therefore resolve their own references to the same canonical form to match it. This covers the session's root file and every file it sublayers, references or payloads. Edits of prims the reloaded file no longer has are dropped from the session. The client then:
  1. re-fetches that one file, bypassing any cached copy, and rebuilds what it shows from it. While it does, it can ignore stage frames (transform, creation, API-schema, attribute and active broadcasts): the file and the snapshot below supersede them. A further `LayerReloaded` for another file is noted and handled the same way.
  2. sends `SnapshotRequest`, because a rebuilt stage no longer holds the session's edits, and processes frames normally again.
  3. sends no updates until the `SnapshotComplete` with its `request_id` has arrived, and takes the base of its next updates from it.

  The reload sends no per-prim frames, so a client must handle `LayerReloaded` this way to show the reloaded file.
- **Commit.** `POST /api/v1/sessions/<id>/commit` is queued behind previously accepted updates. For `embedded-v1`, management permission, the REST session's `base_revision` and an idempotency key are required; missing revision/key yields `428 base_revision_required` / `400 idempotency_key_required`. Completion returns `200` with `committed: true`; pending work returns `202` with `pending: true` and a `status_url` to poll. A pending commit still runs; do not start another publication while waiting. A lost response can be retried with the same key and revision. `409 nothing_to_commit` is distinct from `409 source_version_conflict`; `503 unavailable` means no new commit was queued. After publication, process `LayerReloaded` and the requested snapshot before resuming authoring.

##### API-schema list editing

`SetPrimApiSchemasRequest` authors the `apiSchemas` metadata of one active, defined, editable prim. The protocol is defined in [api_schema.proto](shared/proto_messages/api_schema.proto); its `BaseMessage` fields are `set_prim_api_schemas`, `set_prim_api_schemas_broadcast` and `set_prim_api_schemas_ack`.

API-schema authoring is available in both `legacy` and `embedded-v1`. Embedded members need edit permission and must target a strict descendant of `/World`; rejections report `API_SCHEMA_FAILURE_PERMISSION_DENIED` or `API_SCHEMA_FAILURE_CONTENT_POLICY` respectively. Registered plugin schemas such as `IdtxCollisionBodyAPI` use the same USD validation as built-in API schemas; their schema plugin must be installed on the server. Initial creation attributes follow the same property and value policy as subsequent attribute edits.

Each request contains an ordered array of operations. Each operation replaces one USD list-op bucket with its `schemas` array:

| `ApiSchemaListOpType` | USD list-edit effect |
|----------------------|---------------------|
| `API_SCHEMA_LIST_OP_EXPLICIT` | Replace the schema list, overriding weaker assignments. |
| `API_SCHEMA_LIST_OP_ADDED` | Add schemas absent from the weaker list (legacy USD add). |
| `API_SCHEMA_LIST_OP_PREPENDED` | Place schemas at the front, in array order. |
| `API_SCHEMA_LIST_OP_APPENDED` | Place schemas at the end, in array order. |
| `API_SCHEMA_LIST_OP_DELETED` | Remove schemas supplied by weaker layers. |
| `API_SCHEMA_LIST_OP_ORDERED` | Reorder existing schemas (legacy USD reorder). |

Send the complete desired array for each bucket being edited. Other buckets in the same mode are retained. Switching between explicit and non-explicit modes clears the previous mode, following `SdfTokenListOp::SetItems`. Repeated operations execute in request order. An empty array clears its bucket; explicit-empty blocks all weaker assignments. No operations is a successful no-op.

Schema names use USD identifiers, including `SchemaAPI:instance` for multiple-apply APIs. The server validates applications through `UsdSchemaRegistry` and `CanApplyAPI`, supporting registered plugin schemas as well as built-in schemas. Deletes and ordering also accept syntactically valid unregistered names, so existing opinions remain editable if a plugin is unavailable. Duplicate names within one array fail individually; the same name may appear in different operations.

The valid subset is authored into the session layer and echoed to **every** client, including the initiator, as `SetPrimApiSchemasBroadcast`, under one `server_seq`. Each failing schema gets an `ApiSchemaError` in the initiator's `SetPrimApiSchemasAck`, with its name, typed reason, detail and zero-based request operation/schema indices. An error for an empty array has no `schema_index`. A nonempty operation whose schemas all fail is skipped, preventing an invalid replacement from accidentally clearing valid assignments. If nothing is authored, there is no broadcast or sequence increment.

Apply live echoes to the client's session-layer list op in arrival order. Snapshot schema frames set `replace=true`: reset that prim's local list op to empty non-explicit, then replay the supplied buckets. This preserves deletes, ordering and explicit-empty opinions. Schema frames follow prim creation and precede attribute/active frames, including for soft-deleted subtrees. Schema edits use the same command queue, sidecar persistence and commit flow as other edits; they do not stale transform updates. Recover a missing Ack by requesting a snapshot.

Admission is bounded to 1,024 operations, 1,024 total schema entries and 8 MiB per request. Queue-full, closing-session and over-budget rejections use the same Ack with every entry failed and `server_seq=0`.

Commit preserves schema list edits where they can be combined into one USD list op. When multiple layers' legacy add/reorder opinions cannot be combined, it stores the composed, directly authored schema assignments as an explicit list, preserving their current order.

Example payload in JSON notation (the WebSocket frame is a binary `BaseMessage` protobuf):

```json
{
  "request_id": 42,
  "set_prim_api_schemas": {
    "prim_path": "/Root/Cube",
    "operations": [
      {"type": "API_SCHEMA_LIST_OP_PREPENDED", "schemas": ["PhysicsRigidBodyAPI", "CollectionAPI:parts"]},
      {"type": "API_SCHEMA_LIST_OP_APPENDED", "schemas": ["MaterialBindingAPI"]},
      {"type": "API_SCHEMA_LIST_OP_DELETED", "schemas": ["MotionAPI"]}
    ]
  }
}
```

| Variable               | Default          | Meaning                                                                                                                        |
|------------------------|------------------|--------------------------------------------------------------------------------------------------------------------------------|
| `IDTX_SESSION_WORKERS` | CPU cores, max 4 | Worker threads shared by all sessions to process session commands. A single session never uses more than one worker at a time. |

## Support, Feedback, Contributing

This project is open to feature requests/suggestions, bug reports etc. via [GitHub issues](https://github.com/Immersive-Data-Center-Management/idtx-core/issues). Contribution and feedback are encouraged and always welcome. For more information about how to contribute, the project structure, as well as additional contribution information, see our [Contribution Guidelines](CONTRIBUTING.md).

## Security / Disclosure
If you find any bug that may be a security problem, please follow our instructions at [in our security policy](https://github.com/Immersive-Data-Center-Management/idtx-core/security/policy) on how to report it. Please do not create GitHub issues for security-related doubts or problems.

## Code of Conduct

We as members, contributors, and leaders pledge to make participation in our community a harassment-free experience for everyone. By participating in this project, you agree to abide by its [Code of Conduct](https://github.com/Immersive-Data-Center-Management/.github/blob/main/CODE_OF_CONDUCT.md) at all times.

## Licensing

Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors. Please see our [LICENSE](LICENSE) for copyright and license information. Detailed information including third-party components and their licensing/copyright information is available [via the REUSE tool](https://api.reuse.software/info/github.com/Immersive-Data-Center-Management/idtx-core).

# Run the studio container locally

Run `d-verse.common.repositories.cloud.sap/service/idtx-core:0.7.0-studio`
with the configuration from `bin/.env` and bind mounts that make uploads and
session files directly accessible on your local filesystem.

These commands use Bash or zsh on macOS/Linux. Run them from the repository root
in the same terminal, with Docker running locally (Docker Desktop on macOS) and
your `bin/.env` already configured.

## 1. Prepare the image and local folders

```bash
IMAGE=d-verse.common.repositories.cloud.sap/service/idtx-core:0.7.0-studio
DATA_DIR="$PWD/local/idtx-core"

# Log in with your registry credentials if you are not already authenticated.
docker login d-verse.common.repositories.cloud.sap
docker pull --platform linux/amd64 "$IMAGE"

mkdir -p "$DATA_DIR/uploads" "$DATA_DIR/sessions"
```

The image is built for `linux/amd64`. On Apple silicon, Docker Desktop needs
AMD64 emulation enabled.

| Local folder, relative to the repository | Container path | Contents |
|-----------------------------------------|----------------|----------|
| `local/idtx-core/uploads/` | `/app/uploads` | Uploaded USD files, asset subfolders and generated thumbnails. |
| `local/idtx-core/sessions/` | `/app/sessions` | Session layers and persistent session/catalog metadata. |

The repository already ignores `local/` in Git. You can change `DATA_DIR` to
another absolute local path before creating the folders.

### Include the image's bundled uploads

The image includes files under `uploads/worlds/` and `uploads/USD/`. A bind mount
exposes the local directory's contents and hides the image's existing contents
at that path. To include those bundled files, run this once while your local
uploads folder is still empty:

```bash
docker create --platform linux/amd64 --name idtx-core-studio-seed "$IMAGE"
docker cp idtx-core-studio-seed:/app/uploads/. "$DATA_DIR/uploads/"
docker rm --volumes idtx-core-studio-seed
```

This copies the uploads from a temporary, unstarted container. The server creates
session files when sessions are created.

### Folder permissions

The image runs as UID/GID `65532:65532`. Prepare permissions for your operating
system, then verify actual writes through both mounts.

#### macOS with Docker Desktop

Docker Desktop accesses shared folders through your macOS account. The local
folders and their contents must be writable by that account. Changing their
host ownership to `65532:65532` can cause `PermissionDenied` even when ownership
looks correct inside the container.

If the folders already have that ownership, restore them to your macOS user
(these commands prompt for your Mac's sudo password):

```bash
sudo chown -R "$(id -u):$(id -g)" "$DATA_DIR/uploads" "$DATA_DIR/sessions"
chmod -R u+rwX "$DATA_DIR/uploads" "$DATA_DIR/sessions"
```

If Docker Desktop reports a mount-sharing error, allow access to the repository
or your chosen `DATA_DIR` in its file-sharing settings.

#### Native Linux

On native Linux, prepare the dedicated data folders so that the container's
UID/GID can write and your local user can inspect them:

```bash
sudo chown -R 65532:65532 "$DATA_DIR/uploads" "$DATA_DIR/sessions"
sudo chmod -R u+rwX,go+rX "$DATA_DIR/uploads" "$DATA_DIR/sessions"
```

#### Verify write access

Run this before starting the server. It creates and removes a temporary file in
each mounted directory using the image's default runtime user:

```bash
docker run --rm --platform linux/amd64 --network none \
  --mount "type=bind,source=$DATA_DIR/uploads,target=/app/uploads" \
  --mount "type=bind,source=$DATA_DIR/sessions,target=/app/sessions" \
  --entrypoint /bin/sh "$IMAGE" -ec '
    for directory in /app/uploads /app/sessions; do
      probe=$(mktemp "$directory/.idtx-permission-check.XXXXXX")
      rm "$probe"
      printf "%s: write succeeded\n" "$directory"
    done
  '
```

Both paths should report `write succeeded`. An actual write is important:
Docker Desktop can report writable permission bits while the host denies writes.
If an existing `idtx-core-studio` container already exited with `PermissionDenied`,
apply the ownership repair above for your OS, repeat this check, then run
`docker start idtx-core-studio`.

## 2. Start the server

```bash
docker run --detach \
  --name idtx-core-studio \
  --platform linux/amd64 \
  --publish 0.0.0.0:8080:8080 \
  --env-file "$PWD/bin/.env" \
  --env SERVER_PORT=8080 \
  --env IDTX_UPLOADS_ROOT=/app/uploads \
  --env IDTX_SESSIONS_ROOT=/app/sessions \
  --env IDTX_SESSION_IDLE_TIMEOUT_SECONDS=0 \
  --mount "type=bind,source=$DATA_DIR/uploads,target=/app/uploads" \
  --mount "type=bind,source=$DATA_DIR/sessions,target=/app/sessions" \
  "$IMAGE"
```

- `--env-file` passes the variables from `bin/.env`, including the OIDC/OAuth
  configuration, into the container. Use plain `KEY=value` lines; Docker does
  not evaluate shell expressions or strip surrounding quotes from values.
- The explicit `--env` options take precedence over matching keys in `bin/.env`.
  They align the server's paths with the mounts, set the container port to `8080`
  and disable the image's default 60-second idle-session cleanup for inspection.
- Both mounts are writable. Files written by the server appear in the local
  folders, including newly created subfolders.

The server is available at **http://localhost:8080**. If that host port is busy,
change the publish option to `0.0.0.0:8081:8080` and use port `8081` in your
client and health-check URL.

## 3. Verify and inspect files

```bash
docker logs --tail 100 idtx-core-studio
curl --fail --show-error http://localhost:8080/api/v1/health

docker inspect --format '{{range .Mounts}}{{if eq .Type "bind"}}{{.Source}} -> {{.Destination}} (writable={{.RW}}){{println}}{{end}}{{end}}' idtx-core-studio

find "$DATA_DIR/uploads" "$DATA_DIR/sessions" -print
```

The health endpoint should return HTTP `200`. For startup errors, check the logs
and ensure the container can reach the identity-provider URLs from `bin/.env`.
Use `docker logs --follow idtx-core-studio` to watch subsequent activity; Ctrl+C
exits the log view while the container keeps running.

On macOS, open the data directory in Finder:

```bash
open "$DATA_DIR"
```

Use your client or the [upload and session APIs](../README.md#current-available-endpoints)
to create data. For example:

- An upload to `scenes/cube.usda` appears at
  `local/idtx-core/uploads/scenes/cube.usda`.
- Its generated thumbnail appears at
  `local/idtx-core/uploads/scenes/thumbs/cube.png` once rendering completes.
- A session's edits are stored in
  `local/idtx-core/sessions/<session-id>.usda`. Persistent workspaces also use
  `<session-id>.checkpoint.json`; managed-stage metadata lives under `sessions/catalog/`.

Session edits are flushed periodically (default every two seconds, configurable
with `IDTX_SESSION_FLUSH_INTERVAL_MS`), so allow time for changes to reach disk.

### Session file lifetime

The timeout override disables default idle cleanup. Explicitly ending a session,
per-session expiry settings, or shutting down an ephemeral session can still
remove its files, and those deletions are reflected in the local folder.
Inspect or copy ephemeral session files while the session is running. For
sessions that should survive server restarts, use `persistence_policy:
"persistent_workspace"` and the
[checkpoint workflow](../README.md#saving-and-leaving-a-session).

## 4. Stop, restart or reload configuration

Stop the server:

```bash
docker stop idtx-core-studio
```

Start the same container again with its existing configuration:

```bash
docker start idtx-core-studio
```

After editing `bin/.env` or changing mount/port options, recreate the container
to apply the changes:

```bash
docker stop idtx-core-studio
docker rm --volumes idtx-core-studio
```

Then repeat the `docker run` command from step 2. Removing the container leaves
the bind-mounted local directories in place; session cleanup follows the
lifetime rules above.

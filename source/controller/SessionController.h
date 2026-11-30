/**
 * @file SessionController.h
 * @brief HTTP REST adapter for collaboration session management.
 *
 * The controller is intentionally stateless: it parses requests, delegates
 * to SessionManager, and turns the result into crow::response objects.
 */
#pragma once

#include <memory>

#include <crow/http_request.h>
#include <crow/http_response.h>

#include <idtx/utils/Logger.h>
#include "middleware/JwtAuthHandler.h"

namespace idtx::session
{
class SessionManager;
class StageCatalog;
} // namespace idtx::session

/**
 * @brief HTTP controller for sessions, memberships, persistence operations
 *        and the managed-stage catalog.
 *
 * Callers supply authentication context from @c JwtAuthHandler. Embedded
 * sessions enforce the caller's permissions and token expiry; legacy
 * sessions do not require a principal at the controller level.
 */
class SessionController
{
    IDTX_LOG_CATEGORY("SessionController")

  public:
    /// Authentication state, JWT subject and token expiry supplied by middleware.
    using Principal = idtx::middleware::JwtAuthHandler::context;

    /**
     * @brief Construct a controller backed by a shared session manager.
     *
     * Creates a stage catalog using the manager's file locator.
     *
     * @param manager Session manager used for all session operations; must not
     *                be null. Shared ownership keeps it alive for the
     *                controller's lifetime.
     */
    explicit SessionController(std::shared_ptr<idtx::session::SessionManager> manager);

    /**
     * @brief Release the controller's ownership of the manager and catalog.
     */
    ~SessionController() = default;

    /**
     * @brief List sessions visible to the caller, optionally filtered by mode.
     *
     * Embedded sessions without read permission are omitted. Their returned
     * descriptions include the caller's permissions and available features.
     *
     * @param req       HTTP request with an optional @c mode query parameter
     *                  using a serialized @c idtx::dto::SessionMode value.
     * @param principal Caller authentication context. Defaults to unauthenticated
     *                  access to legacy sessions; embedded sessions require a
     *                  valid, unexpired token and @c read permission.
     * @return 200 with a JSON object containing the @c sessions array, or 400
     *         when the request cannot be processed, including an invalid mode.
     */
    crow::response GetSessionList(const crow::request& req, const Principal& principal = {});

    /**
     * @brief Describe one session and optionally verify its stored mode.
     *
     * @param session_id    Identifier of the session to retrieve.
     * @param principal     Caller authentication context. Defaults to
     *                      unauthenticated access for legacy sessions; embedded
     *                      sessions require an unexpired token and @c read rights.
     * @param expected_mode Expected serialized @c idtx::dto::SessionMode value;
     *                      empty by default to skip the mode check.
     * @return 200 with the session description; 400 for an invalid mode token,
     *         403 for denied access, 404 for an unknown session, or 409 when
     *         the stored mode differs from @p expected_mode.
     */
    crow::response GetSession(const std::string& session_id, const Principal& principal = {},
                              const std::string& expected_mode = {});

    /**
     * @brief Create a legacy or embedded collaboration session for a USD stage.
     *
     * Managed stages require @c embedded-v1, an explicit collaborative mode
     * and stage read permission. Embedded sessions inherit the stage's owner
     * and ACL; enabling @c auto_commit also requires @c manage permission.
     *
     * @param req       HTTP request containing a JSON object with @c usd_file
     *                  or @c stage_id (both, if supplied, must agree). Accepts
     *                  @c idtx::dto::CreateSessionRequest fields and embedded
     *                  options such as @c required_features, @c collaboration_root,
     *                  @c visibility, @c capacity, @c max_prim_count and @c acl,
     *                  plus @c idle_timeout_seconds and @c ttl_seconds. Defaults
     *                  are @c legacy, @c single_edit, @c auto_commit=false and
     *                  @c persistence_policy=ephemeral.
     * @param principal Caller authentication context; unauthenticated by default.
     *                  Embedded creation requires an authenticated, nonempty JWT
     *                  subject with an unexpired token and the required rights.
     * @return 201 with the session description and a @c Location header; 400
     *         for invalid input, 401 for missing embedded authentication, 403
     *         for denied permissions, 404 for a missing stage/file, 409 for
     *         incompatible content, mode or features, or 500 on creation failure.
     */
    crow::response CreateSession(const crow::request& req, const Principal& principal = {});

    /**
     * @brief Remove a session and wait for its queued commands and teardown.
     *
     * Delegates cleanup, including any configured auto-commit, to the manager.
     *
     * @param session_id Identifier of the session to destroy.
     * @param principal  Caller authentication context; unauthenticated by default
     *                   for legacy sessions. Embedded sessions require an
     *                   authenticated, unexpired token with @c manage permission.
     * @return 204 with no body on removal, 403 for denied access, or 404 when
     *         the session does not exist.
     */
    crow::response DeleteSession(const std::string& session_id, const Principal& principal = {});

    /**
     * @brief Publish session overrides to the source USD file and reload it.
     *
     * The session remains open. A queued publish may outlive the HTTP wait;
     * use @c GetOperation to resolve a pending result. Reusing an idempotency
     * key with the same base revision retrieves the retained operation.
     *
     * @param session_id Identifier of the session to publish.
     * @param req        HTTP request with an optional JSON object containing
     *                   @c base_revision and @c idempotency_key. The latter
     *                   falls back to the @c Idempotency-Key header when omitted.
     *                   Both values are required for embedded sessions; the
     *                   default empty request supports legacy commits.
     * @param principal  Caller authentication context; unauthenticated by default
     *                   for legacy sessions. Embedded sessions require an
     *                   authenticated, unexpired token with @c manage permission.
     * @return 200 on completion or 202 while pending, with an operation ID,
     *         status URL and @c Location header. Errors include 400 for invalid
     *         input or a missing key, 403 for denied access, 404 for an unknown
     *         session, 409 for no changes or a source revision conflict, 428
     *         for a missing required revision, 503 when unavailable, or 500
     *         when the commit fails.
     */
    crow::response CommitSession(const std::string& session_id, const crow::request& req = {},
                                 const Principal& principal = {});

    /**
     * @brief Describe supported protocols, collaboration features and limits.
     *
     * @param req       HTTP request with an optional @c session_id query
     *                  parameter to include that session's description.
     * @param principal Caller authentication context. Global capabilities and
     *                  legacy descriptions do not require authentication here;
     *                  an embedded description requires an authenticated,
     *                  unexpired token and @c read permission.
     * @return 200 with protocol metadata and, when requested, a @c session
     *         object; 403 for denied session access or 404 for an unknown session.
     */
    crow::response GetProtocol(const crow::request& req, const Principal& principal);

    /**
     * @brief Admit a caller to an embedded session and issue a membership.
     *
     * Negotiates features and role without opening a WebSocket connection.
     * Membership expiry is capped by both token expiry and the membership
     * lifetime. Participant admission requires runtime presence support and
     * permission to publish presence.
     *
     * @param session_id Identifier of the embedded session to join.
     * @param req        HTTP request with JSON @c profile set to @c embedded-v1
     *                   and a @c mode matching the session. Optional
     *                   @c required_features defaults to an empty set and
     *                   @c role to @c observer; @c inactive and @c participant
     *                   are also supported, subject to mode and permission checks.
     * @param principal  Authenticated caller with an unexpired token and session
     *                   @c read permission; its subject owns the new membership.
     * @return 201 with membership/client IDs, expiry, negotiated features,
     *         permissions, a WebSocket URL and the session description; 400 for
     *         malformed input, 403 for denied access, 404 for an unknown session,
     *         or 409 for incompatible negotiation or exhausted capacity.
     */
    crow::response JoinSession(const std::string& session_id, const crow::request& req, const Principal& principal);

    /**
     * @brief Revoke an embedded session membership.
     *
     * Revocation invalidates subsequent membership authorization checks.
     *
     * @param session_id Identifier of the session containing the membership.
     * @param member_id  Membership ID returned by @c JoinSession.
     * @param principal  Authenticated caller with an unexpired token and either
     *                   @c manage permission, or @c read permission and ownership
     *                   of the specified membership.
     * @return 204 with no body on revocation; 403 for denied access, 404 for an
     *         unknown session or membership, or 409 for a legacy session.
     */
    crow::response RevokeMembership(const std::string& session_id, const std::string& member_id,
                                    const Principal& principal);

    /**
     * @brief Save a durable checkpoint for a persistent workspace session.
     *
     * Persists workspace state without publishing overrides to the source USD
     * file. A pending checkpoint can be queried with @c GetOperation.
     *
     * @param session_id Identifier of a session with @c persistent_workspace
     *                   persistence policy.
     * @param principal  Caller authentication context. Embedded sessions require
     *                   an authenticated, unexpired token and @c manage rights;
     *                   legacy sessions do not require authentication here.
     * @return 200 on completion or 202 while pending, with @c durable_seq,
     *         an operation ID and status URL. Errors are 403 for denied access,
     *         404 for an unknown session, 409 for a different persistence policy,
     *         503 when unavailable, or 500 on checkpoint failure.
     */
    crow::response CheckpointSession(const std::string& session_id, const Principal& principal);

    /**
     * @brief Retrieve the retained status of a publish or checkpoint operation.
     *
     * @param session_id   Identifier of the session that owns the operation.
     * @param operation_id Operation ID returned by @c CommitSession or
     *                     @c CheckpointSession.
     * @param principal    Caller authentication context. Embedded sessions require
     *                     an authenticated, unexpired token and @c manage rights;
     *                     legacy sessions do not require authentication here.
     * @return 200 with the operation's current JSON status, 403 for denied
     *         access, or 404 if the session or retained operation is not found.
     */
    crow::response GetOperation(const std::string& session_id, const std::string& operation_id,
                                const Principal& principal);

    /**
     * @brief List accessible stages with eligibility and pagination metadata.
     *
     * @param req       HTTP request accepting @c name_contains, @c offset
     *                  (default 0), @c limit (default 50, range 1-200), and
     *                  @c eligible query parameters. Setting @c eligible=true
     *                  keeps only embedded-compatible stages; omission or
     *                  @c false includes ineligible stages too.
     * @param principal Caller authentication context. Managed stages are filtered
     *                  by the authenticated subject's @c read permission. Missing
     *                  or expired authentication permits only unmanaged entries.
     * @return 200 with @c stages, @c offset, @c limit, @c total and
     *         @c next_offset; 400 for invalid query values or 500 when the
     *         catalog cannot be read.
     */
    crow::response GetStages(const crow::request& req, const Principal& principal);

    /**
     * @brief Create a managed USD stage owned by the authenticated caller.
     *
     * Repeating the same request and idempotency key for this principal returns
     * the same stage. Reusing the key with different creation options is rejected.
     *
     * @param req       HTTP request containing a JSON object with @c name and
     *                  an @c idempotency_key (or @c Idempotency-Key header).
     *                  Optional @c template, @c collaboration_root,
     *                  @c meters_per_unit and @c up_axis currently accept only
     *                  their defaults: @c empty, @c /World, 1.0 and @c Y.
     *                  An optional @c acl maps subjects to permission objects.
     * @param principal Authenticated caller with a nonempty JWT subject and an
     *                  unexpired token; the subject becomes the stage owner.
     * @return 201 for a new stage or 200 for a replay, with the stage description
     *         and @c replayed flag; 400 for invalid input, 401 for missing or
     *         expired authentication, 409 for an idempotency conflict, or 500
     *         on creation failure.
     */
    crow::response CreateStage(const crow::request& req, const Principal& principal);

    /**
     * @brief Look up retained mutation evidence for the caller and membership.
     *
     * Receipts are scoped to the authenticated subject, membership and request
     * ID. A missing receipt does not establish whether a mutation was applied.
     *
     * @param session_id Identifier of the embedded session.
     * @param member_id  Membership ID that originated the mutation.
     * @param request_id Mutation request ID as an unsigned decimal integer string
     *                   representable by @c std::stoull.
     * @param principal  Authenticated caller with an unexpired token and session
     *                   @c read permission; only its own receipts are returned.
     * @return 200 with the receipt; 400 for an invalid request ID, 403 for denied
     *         access, 404 for an unknown session or an unretained result
     *         (@c result_not_retained), or 409 for a legacy session.
     */
    crow::response GetMutationReceipt(const std::string& session_id, const std::string& member_id,
                                      const std::string& request_id, const Principal& principal);

  private:
    std::shared_ptr<idtx::session::SessionManager> m_manager_;
    std::shared_ptr<idtx::session::StageCatalog> m_catalog_;
};

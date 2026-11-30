/**
 * @file SessionRoutes.h
 * @brief Crow route bindings for collaboration session management.
 */
#pragma once

#include <memory>

#include <crow/common.h>

#include "controller/SessionController.h"

template <typename CrowApp> class SessionRoutes
{
  public:
    SessionRoutes(CrowApp& app, std::shared_ptr<SessionController> sessionController)
        : m_app_(app),
          m_sessionController_(std::move(sessionController))
    {
    }

    ~SessionRoutes() = default;

    void RegisterRoutes()
    {
        // List all currently active sessions.
        CROW_ROUTE(m_app_, "/api/v1/sessions").methods(crow::HTTPMethod::Get)([this](const crow::request& req) {
            return m_sessionController_->GetSessionList(req, Principal(req));
        });

        // Create a new session for a given USD file.
        CROW_ROUTE(m_app_, "/api/v1/sessions").methods(crow::HTTPMethod::Post)([this](const crow::request& req) {
            return m_sessionController_->CreateSession(req, Principal(req));
        });

        // Inspect a specific session.
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>")
            .methods(crow::HTTPMethod::Get)([this](const crow::request& req, const std::string& session_id) {
                const auto mode = req.url_params.get("mode");
                return m_sessionController_->GetSession(session_id, Principal(req), mode ? mode : "");
            });

        // Tear down a specific session.
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>")
            .methods(crow::HTTPMethod::Delete)([this](const crow::request& req, const std::string& session_id) {
                return m_sessionController_->DeleteSession(session_id, Principal(req));
            });

        // Commit a session's overrides back into its original USD file.
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>/commit")
            .methods(crow::HTTPMethod::Post)([this](const crow::request& req, const std::string& session_id) {
                return m_sessionController_->CommitSession(session_id, req, Principal(req));
            });

        CROW_ROUTE(m_app_, "/api/v1/protocol").methods(crow::HTTPMethod::Get)([this](const crow::request& req) {
            return m_sessionController_->GetProtocol(req, Principal(req));
        });
        CROW_ROUTE(m_app_, "/api/v1/stages").methods(crow::HTTPMethod::Get)([this](const crow::request& req) {
            return m_sessionController_->GetStages(req, Principal(req));
        });
        CROW_ROUTE(m_app_, "/api/v1/stages").methods(crow::HTTPMethod::Post)([this](const crow::request& req) {
            return m_sessionController_->CreateStage(req, Principal(req));
        });
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>/join")
            .methods(crow::HTTPMethod::Post)([this](const crow::request& req, const std::string& id) {
                return m_sessionController_->JoinSession(id, req, Principal(req));
            });
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>/memberships/<string>")
            .methods(crow::HTTPMethod::Delete)(
                [this](const crow::request& req, const std::string& id, const std::string& member) {
                    return m_sessionController_->RevokeMembership(id, member, Principal(req));
                });
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>/checkpoint")
            .methods(crow::HTTPMethod::Post)([this](const crow::request& req, const std::string& id) {
                return m_sessionController_->CheckpointSession(id, Principal(req));
            });
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>/operations/<string>")
            .methods(crow::HTTPMethod::Get)(
                [this](const crow::request& req, const std::string& id, const std::string& operation) {
                    return m_sessionController_->GetOperation(id, operation, Principal(req));
                });
        CROW_ROUTE(m_app_, "/api/v1/sessions/<string>/memberships/<string>/requests/<string>")
            .methods(crow::HTTPMethod::Get)([this](const crow::request& req, const std::string& id,
                                                   const std::string& member, const std::string& request_id) {
                return m_sessionController_->GetMutationReceipt(id, member, request_id, Principal(req));
            });
    }

  private:
    SessionController::Principal Principal(const crow::request& req)
    {
        const auto auth = m_app_.template get_middleware<idtx::middleware::JwtAuthHandler>().AuthenticateRequest(req);
        return {auth.success, auth.message, auth.sub, auth.expires_at};
    }
    CrowApp& m_app_;
    std::shared_ptr<SessionController> m_sessionController_;
};

// Copyright 2026 SAP SE or an SAP affiliate company and idtx-core contributors.
// SPDX-License-Identifier: Apache-2.0
#include <doctest/doctest.h>
#include "middleware/JwtAuthHandler.h"

TEST_CASE("Disabled authentication does not manufacture an ACL principal")
{
    idtx::middleware::JwtAuthHandler handler;
    idtx::middleware::OidcConfiguration config;
    config.enabled = false;
    handler.configure(config);
    crow::request request;
    request.add_header("Authorization", "Bearer invalid");
    const auto result = handler.AuthenticateRequest(request);
    CHECK(handler.AuthenticationDisabled());
    CHECK_FALSE(result.success);
    CHECK(result.sub.empty());
    CHECK(result.expires_at == 0);
}

//
// Unit tests for CloudflareDriver (driver/cloudflare/)
//
// Verifies (through the v1 ABI entries and FakeHostServices):
//   - descriptor returns expected metadata (name/version/author/capabilities).
//   - update builds the correct Cloudflare API URL, method, auth header, body.
//   - update uses config values for zone/record IDs.
//   - update with missing config fields returns INVALID_CONFIG.
//   - update succeeds for success=true responses.
//   - update returns UPSTREAM_REJECTED for success=false / unparseable responses.
// =============================================================================

#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <glaze/glaze.hpp>
#include <glaze/json/generic_fwd.hpp>
#include <gtest/gtest.h>
#include <yaddnsc/sdk/driver_abi.h>
#include <yaddnsc/sdk/format.hpp>

#include "abi_test_harness.hpp"

// ── Shared fixtures ──────────────────────────────────────────────────────────

namespace {
namespace fmt = yaddnsc::sdk::fmt;
constexpr std::string_view CONFIG = R"({
        "zone_id": "myzone",
        "record_id": "rec123",
        "token": "mytoken"
    })";

std::string make_success_response(std::string_view type, std::string_view name, std::string_view content, int ttl,
                                  bool proxied) {
    // Mirrors the real Cloudflare API response, which carries fields the
    // driver does not model (settings/meta/created_on/...); parsing must
    // tolerate them (glaze errors on unknown keys by default).
    return std::string{R"({"success":true,"errors":[],"messages":[],"result":{"id":"rec123","name":")"} +
           std::string{name} + R"(","type":")" + std::string{type} + R"(","content":")" + std::string{content} +
           R"(","ttl":)" + std::to_string(ttl) + (proxied ? R"(,"proxied":true)" : R"(,"proxied":false)") +
           R"(,"proxiable":false,"settings":{"ipv4_only":false,"ipv6_only":false},)" +
           R"("meta":{"auto_added":false},"tags":[],"comment":null,)" +
           R"("created_on":"2024-01-01T00:00:00.000000Z","modified_on":"2024-01-01T00:00:00.000000Z"}})";
}
}  // namespace

// ── Tests ──────────────────────────────────────────────────────────────────

TEST(CloudflareDriverTest, Descriptor_ReturnsExpectedMetadata) {
    const yaddnsc_driver_descriptor* descriptor = nullptr;
    ASSERT_EQ(yaddnsc_driver_get_descriptor(&descriptor), YADDNSC_STATUS_OK);
    ASSERT_NE(descriptor, nullptr);
    EXPECT_EQ(descriptor->magic, YADDNSC_DRIVER_MAGIC);
    EXPECT_EQ(descriptor->abi_major, YADDNSC_DRIVER_ABI_MAJOR);
    EXPECT_EQ(descriptor->abi_minor, UINT16_C(1));  // async SDK drivers require ABI 1.1
    EXPECT_EQ(std::string_view(descriptor->name.data, descriptor->name.size), "cloudflare");
    EXPECT_EQ(std::string_view(descriptor->description.data, descriptor->description.size),
              "Updates DNS records via the Cloudflare API");
    EXPECT_EQ(std::string_view(descriptor->author.data, descriptor->author.size), "Kotarou");
    EXPECT_EQ(std::string_view(descriptor->version.data, descriptor->version.size), "2.1.0");
    EXPECT_NE(descriptor->capabilities & YADDNSC_DRIVER_CAPABILITY_A, 0u);
    EXPECT_NE(descriptor->capabilities & YADDNSC_DRIVER_CAPABILITY_AAAA, 0u);
}

TEST(CloudflareDriverTest, Update_BasicARecord) {
    FakeHostServices fake;
    fake.queue_response(200, make_success_response("A", "www.example.com", "1.2.3.4", 30, false));

    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    ASSERT_EQ(result.create_status, YADDNSC_STATUS_OK) << result.error_message;
    ASSERT_EQ(result.status, YADDNSC_STATUS_OK) << result.error_message;

    ASSERT_EQ(fake.requests.size(), 1u);
    const auto& request = fake.requests[0];

    // Check URL
    EXPECT_EQ(request.url, "https://api.cloudflare.com/client/v4/zones/myzone/dns_records/rec123");

    // Check method and content type
    EXPECT_EQ(request.method, YADDNSC_HTTP_PUT);
    EXPECT_EQ(request.content_type, "application/json");

    // Check auth header
    const auto auth = request.header("Authorization");
    ASSERT_TRUE(auth.has_value());
    EXPECT_EQ(*auth, "Bearer mytoken");

    // Check request body contains expected fields
    ASSERT_TRUE(request.body.has_value());
    const auto& body = *request.body;
    EXPECT_TRUE(body.find(R"("type":"A")") != std::string::npos);
    EXPECT_TRUE(body.find(R"("content":"1.2.3.4")") != std::string::npos);
    EXPECT_TRUE(body.find(R"("name":"www")") != std::string::npos);
}

TEST(CloudflareDriverTest, Update_WithTtlAndProxied) {
    FakeHostServices fake;
    fake.queue_response(200, make_success_response("AAAA", "example.com", "10.0.0.1", 120, true));

    const auto result =
        run_abi_update(fake, R"({"zone_id":"z1","record_id":"r1","token":"t1","ttl":120,"proxied":true})", "10.0.0.1",
                       "AAAA", "example.com", "@", "example.com");
    ASSERT_EQ(result.status, YADDNSC_STATUS_OK) << result.error_message;

    ASSERT_EQ(fake.requests.size(), 1u);
    ASSERT_TRUE(fake.requests[0].body.has_value());
    const auto& body = *fake.requests[0].body;
    EXPECT_TRUE(body.find(R"("type":"AAAA")") != std::string::npos);
    EXPECT_TRUE(body.find(R"("ttl":120)") != std::string::npos);
    EXPECT_TRUE(body.find(R"("proxied":true)") != std::string::npos);
    EXPECT_TRUE(body.find(R"("content":"10.0.0.1")") != std::string::npos);
}

TEST(CloudflareDriverTest, Update_MissingZoneId_ReturnsInvalidConfig) {
    FakeHostServices fake;
    const auto result =
        run_abi_update(fake, R"({"record_id":"r1","token":"t1"})", "1.2.3.4", "A", "example.com", "@", "example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_INVALID_CONFIG);
    EXPECT_TRUE(result.error_message.starts_with("Driver configuration parse error:")) << result.error_message;
    EXPECT_TRUE(fake.requests.empty());
}

TEST(CloudflareDriverTest, Update_MissingToken_ReturnsInvalidConfig) {
    FakeHostServices fake;
    const auto result =
        run_abi_update(fake, R"({"zone_id":"z1","record_id":"r1"})", "1.2.3.4", "A", "example.com", "@", "example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_INVALID_CONFIG);
    EXPECT_TRUE(result.error_message.starts_with("Driver configuration parse error:")) << result.error_message;
    EXPECT_TRUE(fake.requests.empty());
}

TEST(CloudflareDriverTest, Update_SuccessWithoutResult_ReturnsOk) {
    // Cloudflare can return success=true with no result field for certain operations.
    FakeHostServices fake;
    fake.queue_response(200, R"({"success":true,"errors":[],"messages":[]})");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_OK) << result.error_message;
}

TEST(CloudflareDriverTest, Update_ErrorWithSource_ReturnsUpstreamRejected) {
    FakeHostServices fake;
    fake.queue_response(400, R"({
        "success": false,
        "errors": [{"code": 7003, "message": "Could not find zone", "source": {"pointer": "/zone_id"}}],
        "messages": []
    })");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_UPSTREAM_REJECTED);
    // The provider's own error detail reaches the update result.
    EXPECT_EQ(result.error_message, "Cloudflare API error 7003 at /zone_id: Could not find zone");
}

TEST(CloudflareDriverTest, Update_ErrorWithoutSource_ReturnsUpstreamRejected) {
    FakeHostServices fake;
    fake.queue_response(400, R"({
        "success": false,
        "errors": [{"code": 9003, "message": "Record not found"}],
        "messages": []
    })");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_UPSTREAM_REJECTED);
}

TEST(CloudflareDriverTest, Update_UnparseableBody_ReturnsUpstreamRejected) {
    FakeHostServices fake;
    fake.queue_response(200, "not-json-at-all");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_UPSTREAM_REJECTED);
}

TEST(CloudflareDriverTest, Update_EmptyBody_ReturnsUpstreamRejected) {
    FakeHostServices fake;
    fake.queue_response(200, "");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_UPSTREAM_REJECTED);
}

TEST(CloudflareDriverTest, Update_MultipleErrors_ReturnsUpstreamRejected) {
    FakeHostServices fake;
    fake.queue_response(400, R"({
        "success": false,
        "errors": [
            {"code": 1001, "message": "First error"},
            {"code": 1002, "message": "Second error"}
        ],
        "messages": []
    })");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_UPSTREAM_REJECTED);
}

TEST(CloudflareDriverTest, Update_TransportError_PropagatesStatus) {
    FakeHostServices fake;
    fake.queue_error(YADDNSC_STATUS_NETWORK_ERROR, "connection refused");
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(result.status, YADDNSC_STATUS_NETWORK_ERROR);
    EXPECT_EQ(result.error_message, "connection refused");
}

// ── validate (OPTIONAL yaddnsc_driver_async_validate entry) ────────────────────────
//
// Validation is a pure parse of driver_params against the driver's schema: a
// valid config passes; a missing required key and malformed JSON both map to
// YADDNSC_STATUS_INVALID_CONFIG. No HTTP exchange is queued or expected.

TEST(CloudflareDriverTest, Validate_ValidConfig_Succeeds) {
    FakeHostServices fake;
    const auto result = run_abi_validate(fake, CONFIG);
    EXPECT_EQ(result.create_status, YADDNSC_STATUS_OK) << result.error_message;
    EXPECT_EQ(result.status, YADDNSC_STATUS_OK) << result.error_message;
    EXPECT_TRUE(fake.requests.empty());
}

TEST(CloudflareDriverTest, Validate_MissingZoneId_ReturnsInvalidConfig) {
    FakeHostServices fake;
    const auto result = run_abi_validate(fake, R"({"record_id":"rec123","token":"mytoken"})");
    EXPECT_EQ(result.create_status, YADDNSC_STATUS_OK) << result.error_message;
    EXPECT_EQ(result.status, YADDNSC_STATUS_INVALID_CONFIG);
    EXPECT_TRUE(result.error_message.starts_with("Driver configuration parse error:")) << result.error_message;
    EXPECT_TRUE(fake.requests.empty());
}

TEST(CloudflareDriverTest, Validate_MalformedJson_ReturnsInvalidConfig) {
    FakeHostServices fake;
    const auto result = run_abi_validate(fake, R"({invalid)");
    EXPECT_EQ(result.status, YADDNSC_STATUS_INVALID_CONFIG);
    EXPECT_TRUE(fake.requests.empty());
}

TEST(CloudflareDriverTest, Entries_NullArgumentsRejected) {
    EXPECT_EQ(yaddnsc_driver_get_descriptor(nullptr), YADDNSC_STATUS_INVALID_ARGUMENT);
    EXPECT_EQ(yaddnsc_driver_update_async_begin(nullptr, nullptr, nullptr), YADDNSC_STATUS_INVALID_ARGUMENT);
    yaddnsc_driver_async_destroy(nullptr);  // must be a no-op, must not crash
}

TEST(CloudflareDriverTest, ValidateAndUpdateRejectInvalidRequiredFieldsBeforeHttp) {
    for (const auto field : {"zone_id", "record_id", "token"}) {
        for (int kind = 0; kind < 4; ++kind) {
            glz::generic config;
            ASSERT_FALSE(glz::read_json(config, CONFIG));
            if (kind == 0)
                config[field] = std::string{};
            else if (kind == 1)
                config[field] = nullptr;
            else if (kind == 2)
                config[field] = 42;
            else
                config.get_object().erase(field);
            const auto json = glz::write_json(config);
            ASSERT_TRUE(json);
            FakeHostServices fake;
            EXPECT_EQ(run_abi_validate(fake, *json).status, YADDNSC_STATUS_INVALID_CONFIG) << field << " kind " << kind;
            EXPECT_EQ(run_abi_update(fake, *json, "1.2.3.4", "A", "example.com", "www", "www.example.com").status,
                      YADDNSC_STATUS_INVALID_CONFIG)
                << field << " kind " << kind;
            EXPECT_TRUE(fake.requests.empty());
        }
    }
}

TEST(CloudflareDriverTest, ValidateAndUpdateRejectNegativeTtlBeforeHttp) {
    glz::generic config;
    ASSERT_FALSE(glz::read_json(config, CONFIG));
    config["ttl"] = -1;
    const auto json = glz::write_json(config);
    ASSERT_TRUE(json);
    FakeHostServices fake;
    const auto validation = run_abi_validate(fake, *json);
    EXPECT_EQ(validation.status, YADDNSC_STATUS_INVALID_CONFIG);
    EXPECT_EQ(validation.error_message, "Parameter 'ttl' must not be negative");
    const auto update = run_abi_update(fake, *json, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    EXPECT_EQ(update.status, YADDNSC_STATUS_INVALID_CONFIG);
    EXPECT_EQ(update.error_message, validation.error_message);
    EXPECT_TRUE(fake.requests.empty());
}

TEST(CloudflareDriverTest, Update_DefaultTtlIsAutomatic) {
    FakeHostServices fake;
    fake.queue_response(200, make_success_response("A", "www.example.com", "1.2.3.4", 1, false));
    const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
    ASSERT_EQ(result.status, YADDNSC_STATUS_OK) << result.error_message;
    ASSERT_EQ(fake.requests.size(), 1u);
    ASSERT_TRUE(fake.requests[0].body.has_value());
    EXPECT_NE(fake.requests[0].body->find(R"("ttl":1)"), std::string::npos);
}

TEST(CloudflareDriverTest, Update_SupportedTtlBoundariesAreAccepted) {
    for (const int ttl : {1, 30, 60, 86400}) {
        FakeHostServices fake;
        fake.queue_response(200, make_success_response("A", "www.example.com", "1.2.3.4", ttl, false));
        const std::string json =
            fmt::format(R"({{"zone_id":"myzone","record_id":"rec123","token":"mytoken","ttl":{}}})", ttl);
        const auto result = run_abi_update(fake, json, "1.2.3.4", "A", "example.com", "www", "www.example.com");
        ASSERT_EQ(result.status, YADDNSC_STATUS_OK) << ttl << ": " << result.error_message;
        ASSERT_EQ(fake.requests.size(), 1u) << ttl;
        EXPECT_NE(fake.requests[0].body->find(fmt::format(R"("ttl":{})", ttl)), std::string::npos) << ttl;
    }
}

TEST(CloudflareDriverTest, ValidateAndUpdateRejectUnsupportedTtlBeforeHttp) {
    for (const int ttl : {0, 2, 29, 86401}) {
        const std::string json =
            fmt::format(R"({{"zone_id":"myzone","record_id":"rec123","token":"mytoken","ttl":{}}})", ttl);
        FakeHostServices fake;
        EXPECT_EQ(run_abi_validate(fake, json).status, YADDNSC_STATUS_INVALID_CONFIG) << ttl;
        EXPECT_EQ(run_abi_update(fake, json, "1.2.3.4", "A", "example.com", "www", "www.example.com").status,
                  YADDNSC_STATUS_INVALID_CONFIG)
            << ttl;
        EXPECT_TRUE(fake.requests.empty()) << ttl;
    }
}

TEST(CloudflareDriverTest, Update_SharedRejectionLogMatchesHttpSeverity) {
    const std::uint32_t statuses[] = {401, 429};
    const yaddnsc_log_level levels[] = {YADDNSC_LOG_ERROR, YADDNSC_LOG_WARN};
    for (std::size_t index = 0; index < std::size(statuses); ++index) {
        FakeHostServices fake;
        fake.queue_response(statuses[index], R"({"success":false,"errors":[],"messages":[]})");
        const auto result = run_abi_update(fake, CONFIG, "1.2.3.4", "A", "example.com", "www", "www.example.com");
        ASSERT_FALSE(result.status == YADDNSC_STATUS_OK);
        int matching_logs = 0;
        for (const auto& log : fake.logs) {
            if (log.message.find("update rejected by upstream") != std::string::npos) {
                ++matching_logs;
                EXPECT_EQ(log.level, levels[index]) << statuses[index];
            }
        }
        EXPECT_EQ(matching_logs, 1) << statuses[index];
    }
}

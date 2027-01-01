//
// Unit tests for http::H2Runtime dynamic loading and ABI 14 validation.
//

#include "infrastructure/http/h2_runtime.h"

#include <string>

#include <gtest/gtest.h>

#include "infrastructure/http/h2/api.h"

namespace {

TEST(H2Runtime, LoadFromPath_MissingFile_ReturnsNull) {
    EXPECT_EQ(http::H2Runtime::load_from_path("yaddnsc_definitely_missing_nghttp2_12345.so"), nullptr);
}

TEST(H2Runtime, LoadFromPath_EmbeddedNul_ReturnsNull) {
    std::string path = "libnghttp2.so.14";
    path.push_back('\0');
    path += ".ignored";
    EXPECT_EQ(http::H2Runtime::load_from_path(std::move(path)), nullptr);
}

TEST(H2Runtime, LoadFromPath_OldVersion_ReturnsNull) {
    EXPECT_EQ(http::H2Runtime::load_from_path(YADDNSC_NGHTTP2_OLD_VERSION_FIXTURE), nullptr);
}

TEST(H2Runtime, LoadFromPath_MissingSymbols_ReturnsNull) {
    EXPECT_EQ(http::H2Runtime::load_from_path(YADDNSC_NGHTTP2_MISSING_SYMBOLS_FIXTURE), nullptr);
}

TEST(H2Runtime, LoadDefault_HostNghttp2_ResolvesAllAbi14Symbols) {
    const auto runtime = http::H2Runtime::load_default();
    if (!runtime) {
        GTEST_SKIP() << "Host libnghttp2 ABI 14 (>= 1.41.0) is not available";
    }

    EXPECT_FALSE(runtime->version().empty());
    EXPECT_GE(runtime->version_num(), http::detail::MIN_NGHTTP2_VERSION_NUM);
    EXPECT_FALSE(runtime->library_path().empty());

    const auto& api = http::detail::H2RuntimeAccess::api(*runtime);
    EXPECT_TRUE(api.complete());
    ASSERT_NE(api.strerror, nullptr);
    EXPECT_NE(api.strerror(0), nullptr);
}

}  // namespace

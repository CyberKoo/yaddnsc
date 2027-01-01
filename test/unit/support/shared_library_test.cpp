//
// Unit tests for support::SharedLibrary (POSIX dlopen/dlsym/dlclose RAII).
//

#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "support/platform/shared_library.h"

namespace {

TEST(SharedLibrary, DefaultConstructed_IsUnloadedAndResolveReturnsNull) {
    const support::SharedLibrary library;
    EXPECT_FALSE(library.loaded());
    EXPECT_TRUE(library.path().empty());
    EXPECT_EQ(library.resolve("printf"), nullptr);
    EXPECT_EQ(library.resolve(nullptr), nullptr);
}

TEST(SharedLibrary, Open_EmbeddedNul_ReturnsError) {
    std::string path = "libmissing.so";
    path.push_back('\0');
    path += ".ignored";

    const auto opened = support::SharedLibrary::open(path);
    ASSERT_FALSE(opened.has_value());
    EXPECT_NE(opened.error().find("NUL"), std::string::npos);
}

TEST(SharedLibrary, Open_MissingPath_ReturnsError) {
    const auto opened = support::SharedLibrary::open("yaddnsc_definitely_nonexistent_library_12345.so");
    ASSERT_FALSE(opened.has_value());
    EXPECT_FALSE(opened.error().empty());
}

TEST(SharedLibrary, MoveOperations_TransferStateCleanly) {
    support::SharedLibrary first;
    support::SharedLibrary second{std::move(first)};
    EXPECT_FALSE(second.loaded());
    EXPECT_TRUE(second.path().empty());
    EXPECT_EQ(second.resolve(nullptr), nullptr);

    support::SharedLibrary third;
    third = std::move(second);
    EXPECT_FALSE(third.loaded());
    EXPECT_TRUE(third.path().empty());
    EXPECT_EQ(third.resolve("malloc"), nullptr);
}

}  // namespace

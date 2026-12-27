#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <yaddnsc/sdk/xml_raii.hpp>

TEST(XmlRaii, ReadsFirstAndAllTextAndRejectsOversizedInputBeforeAccess) {
    auto document = yaddnsc::sdk::xml::XmlDocument::parse("<root><item>one</item><item>two</item></root>");
    ASSERT_TRUE(document);
    EXPECT_EQ(document->first_text("/root/item"), "one");
    EXPECT_EQ(document->all_text("/root/item"), (std::vector<std::string>{"one", "two"}));
    EXPECT_FALSE(document->first_text("/root/missing"));
    EXPECT_TRUE(document->all_text("/root/missing").empty());
    const std::string_view oversized("x", static_cast<std::size_t>(std::numeric_limits<int>::max()) + 1);
    EXPECT_FALSE(yaddnsc::sdk::xml::XmlDocument::parse(oversized));
}

TEST(XmlRaii, MoveAssignmentReleasesPreviousContextBeforeDocument) {
    auto first = yaddnsc::sdk::xml::XmlDocument::parse("<root><v>first</v></root>");
    auto second = yaddnsc::sdk::xml::XmlDocument::parse("<root><v>second</v></root>");
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);

    *first = std::move(*second);
    EXPECT_EQ(first->first_text("/root/v"), "second");
}

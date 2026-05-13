#include "ftd/filename.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

TEST(Filename, AcceptsSimpleNames) {
    EXPECT_TRUE(ftd::is_valid_filename("firmware.bin"));
    EXPECT_TRUE(ftd::is_valid_filename("a"));
    EXPECT_TRUE(ftd::is_valid_filename("config_v2.3.json"));
}

TEST(Filename, RejectsEmpty) {
    EXPECT_FALSE(ftd::is_valid_filename(""));
}

TEST(Filename, RejectsTooLong) {
    EXPECT_FALSE(ftd::is_valid_filename(std::string(256, 'a')));
    EXPECT_TRUE(ftd::is_valid_filename(std::string(255, 'a')));
}

TEST(Filename, RejectsPathTraversal) {
    EXPECT_FALSE(ftd::is_valid_filename(".."));
    EXPECT_FALSE(ftd::is_valid_filename("../etc/passwd"));
    EXPECT_FALSE(ftd::is_valid_filename("foo/../bar"));
}

TEST(Filename, RejectsPathSeparators) {
    EXPECT_FALSE(ftd::is_valid_filename("/etc/passwd"));
    EXPECT_FALSE(ftd::is_valid_filename("foo/bar"));
    EXPECT_FALSE(ftd::is_valid_filename("foo\\bar"));
}

TEST(Filename, RejectsControlChars) {
    EXPECT_FALSE(ftd::is_valid_filename(std::string{"foo\nbar"}));
    EXPECT_FALSE(ftd::is_valid_filename(std::string{"foo\tbar"}));
    EXPECT_FALSE(ftd::is_valid_filename(std::string{"foo\x7F"}));
}

}  // namespace

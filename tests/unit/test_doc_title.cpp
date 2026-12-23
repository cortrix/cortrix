#include <gtest/gtest.h>

#include "cortrix/common/doc_title.h"

using cortrix::FilenameStem;
using cortrix::PathStem;
using cortrix::RealDocTitle;

TEST(RealDocTitleTest, ReturnsATrimmedCallerTitle) {
    EXPECT_EQ(RealDocTitle("  Plan \n", "a.txt"), "Plan");
}

TEST(RealDocTitleTest, EmptyAndBlankAreNone) {
    EXPECT_EQ(RealDocTitle("", "a.txt"), "");
    EXPECT_EQ(RealDocTitle(" \t\r\n", "a.txt"), "");
}

TEST(RealDocTitleTest, TheFilenameIsNotATitle) {
    EXPECT_EQ(RealDocTitle("a.txt", "a.txt"), "");
    EXPECT_EQ(RealDocTitle("/in/a.txt", "/in/a.txt"), "");
    EXPECT_EQ(RealDocTitle("a.txt", "/in/a.txt"), "");
    EXPECT_EQ(RealDocTitle("a.txt", "C:\\in\\a.txt"), "");
    EXPECT_EQ(RealDocTitle(" a.txt ", "/in/a.txt"), "");
}

TEST(RealDocTitleTest, ComparisonIsCaseSensitiveAndExact) {
    EXPECT_EQ(RealDocTitle("A.txt", "a.txt"), "A.txt");
    EXPECT_EQ(RealDocTitle("a", "a.txt"), "a");
    EXPECT_EQ(RealDocTitle("in", "/in/a.txt"), "in");
}

TEST(FilenameStemTest, StripsOnlyTheLastExtension) {
    EXPECT_EQ(FilenameStem("report.pdf"), "report");
    EXPECT_EQ(FilenameStem("a.b.c.pdf"), "a.b.c");
    EXPECT_EQ(FilenameStem("README"), "README");
    EXPECT_EQ(FilenameStem(".gitignore"), ".gitignore");
}

TEST(PathStemTest, UsesTheLastSegmentOfEitherSeparator) {
    EXPECT_EQ(PathStem("/in/report.pdf"), "report");
    EXPECT_EQ(PathStem("C:\\in\\report.pdf"), "report");
    EXPECT_EQ(PathStem("report.pdf"), "report");
    EXPECT_EQ(PathStem(""), "");
}

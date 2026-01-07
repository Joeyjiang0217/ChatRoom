#include <gtest/gtest.h>
#include <string>

int Add(int a, int b) {
    return a + b;
}


TEST(SampleTest, AddCase1) {
    ASSERT_EQ(Add(2, 3), 5);
    ASSERT_LT(Add(2, 3), 10);
}

TEST(SampleTest, StringComparisonTest) {
    std::string str1 = "hello";
    std::string str2 = "Hello";
    std::string str3 = "world";

    ASSERT_EQ(str1, str2);
    ASSERT_NE(str1, str3);
}


int main(int argc, char *argv[]) 
{
    // Initialization of the Unit Testing Framework
    ::testing::InitGoogleTest(&argc, argv);

    // Run all the tests that were declared with TEST()
    return RUN_ALL_TESTS();
}
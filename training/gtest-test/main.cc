// #include <iostream>
// #include <unordered_map>
// #include <gtest/gtest.h>

// // 全局共享数据
// std::unordered_map<std::string, std::string> dict;

// // 继承 testing::Environment，重写 SetUp 和 TearDown
// class HashTestEnv : public testing::Environment
// {
// public:
//     virtual void SetUp() override
//     {
//         std::cout << "测试前：提前准备数据!!\n";
//         dict.insert(std::make_pair("Hello", "你好"));
//         dict.insert(std::make_pair("hello", "你好"));
//         dict.insert(std::make_pair("雷吼",  "你好"));
//     }

//     virtual void TearDown() override
//     {
//         std::cout << "测试结束后：清理数据!!\n";
//         dict.clear();
//     }
// };

// TEST(hash_case_test, find_test)
// {
//     auto it = dict.find("hello");
//     ASSERT_NE(it, dict.end());   // 找得到，不等于 end() 才通过
// }

// TEST(hash_case_test, size_test)
// {
//     ASSERT_GT(dict.size(), 0);   // size > 0 才通过
// }

// int main(int argc, char *argv[])
// {
//     // 注意：AddGlobalTestEnvironment 必须在 InitGoogleTest 之前
//     testing::AddGlobalTestEnvironment(new HashTestEnv);
//     testing::InitGoogleTest(&argc, argv);
//     return RUN_ALL_TESTS();
// }



// #include <iostream>
// #include <unordered_map>
// #include <gtest/gtest.h>

// // 继承 testing::Test，数据作为成员变量放在类里
// class HashTestEnv1 : public testing::Test
// {
// public:
//     // 静态函数：整个套件第一个用例开始前调用一次
//     static void SetUpTestCase()
//     {
//         std::cout << "环境1 第一个TEST之前调用\n";
//     }

//     // 静态函数：整个套件最后一个用例结束后调用一次
//     static void TearDownTestCase()
//     {
//         std::cout << "环境1 最后一个TEST之后调用\n";
//     }

// public:
//     // dict 是成员变量，不是全局变量
//     std::unordered_map<std::string, std::string> dict;
// };

// // TEST_F 第一个参数必须是类名
// TEST_F(HashTestEnv1, insert_test)
// {
//     std::cout << "环境1，中间 insert 测试\n";
//     dict.insert(std::make_pair("Hello", "你好"));
//     dict.insert(std::make_pair("hello", "你好"));
//     dict.insert(std::make_pair("雷吼",  "你好"));
//     auto it = dict.find("hello");
//     ASSERT_NE(it, dict.end());
// }

// // 注意：这个用例会失败，原因待会解释
// TEST_F(HashTestEnv1, sizeof_test)
// {
//     std::cout << "环境1，中间 size 测试\n";
//     ASSERT_GT(dict.size(), 0);   // 期望 size > 0，但实际会是 0
// }

// int main(int argc, char *argv[])
// {
//     // 不需要注册，直接初始化跑就行
//     testing::InitGoogleTest(&argc, argv);
//     return RUN_ALL_TESTS();
// }

#include <iostream>
#include <unordered_map>
#include <gtest/gtest.h>

class HashTestEnv2 : public testing::Test
{
public:
    // 套件级：整个套件开头/结尾各跑一次（和 TestSuite 事件一样）
    static void SetUpTestCase()
    {
        std::cout << "环境2 第一个TEST之前被调用，进行总体环境配置\n";
    }
    static void TearDownTestCase()
    {
        std::cout << "环境2 最后一个TEST之后被调用，进行总体环境清理\n";
    }

    // 用例级：每个用例开始前都调一次，插入基础数据
    virtual void SetUp() override
    {
        std::cout << "环境2 测试前：提前准备数据!!\n";
        dict.insert(std::make_pair("bye",    "再见"));
        dict.insert(std::make_pair("see you","再见"));
    }

    // 用例级：每个用例结束后都调一次，清空数据
    virtual void TearDown() override
    {
        std::cout << "环境2 测试结束后：清理数据!!\n";
        dict.clear();
    }

public:
    std::unordered_map<std::string, std::string> dict;
};

// SetUp 已插入 2 条，这里再插 1 条，size 应该是 3
TEST_F(HashTestEnv2, insert_test)
{
    std::cout << "环境2，中间测试\n";
    dict.insert(std::make_pair("hello", "你好"));
    ASSERT_EQ(dict.size(), 3);
}

// 这个用例开始时框架重新 new 了一个对象并调用 SetUp，
// 所以 dict 里只有 SetUp 插的 2 条，"hello" 不存在
TEST_F(HashTestEnv2, size_test)
{
    std::cout << "环境2，中间 size 测试\n";
    auto it = dict.find("hello");
    ASSERT_EQ(it, dict.end());    // hello 不存在，it == end() 才通过
    ASSERT_EQ(dict.size(), 2);    // 只有 SetUp 插的 2 条
}

int main(int argc, char *argv[])
{
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
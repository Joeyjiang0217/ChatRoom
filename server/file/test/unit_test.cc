// Local unit tests: no etcd, no network, no running service required.
//   ./unit_test
#include <gtest/gtest.h>
#include <set>
#include <string>
#include <filesystem>
#include "utils.hpp"
#include "logger.hpp"

// ------------------------------------------------------------- id formatting
TEST(utils_uuid, format_is_valid) {
    for (int i = 0; i < 1000; ++i) {
        const std::string id = chat_im::uuid();
        ASSERT_EQ(id.size(), chat_im::kIdLen) << id;
        ASSERT_TRUE(chat_im::validFileId(id)) << id;
    }
}

// Turns the path-traversal defense into an executable assertion: a generated id
// never contains a path separator or '.', so using it as a filename cannot
// escape the storage directory.
TEST(utils_uuid, never_contains_path_chars) {
    for (int i = 0; i < 20000; ++i) {
        const std::string id = chat_im::uuid();
        ASSERT_EQ(id.find('/'), std::string::npos) << id;
        ASSERT_EQ(id.find('\\'), std::string::npos) << id;
        ASSERT_EQ(id.find('.'), std::string::npos) << id;
    }
}

TEST(utils_uuid, uniqueness_100k) {
    const int N = 100000;
    std::set<std::string> ids;
    for (int i = 0; i < N; ++i) ids.insert(chat_im::uuid());
    ASSERT_EQ(ids.size(), static_cast<size_t>(N));
}

// ------------------------------------------------- validation blocks traversal
TEST(utils_validid, rejects_traversal_payloads) {
    const char *bad[] = {
        "../../etc/passwd",
        "..",
        ".",
        "/etc/passwd",
        "a/b",
        "....//....//etc/passwd",
        "",
        "ZZZZZZZZ-ZZZZZZZZ-ZZZZ",   // not hex (uppercase is rejected too)
        "12345678-12345678-123",     // too short
        "12345678-12345678-12345",   // too long
        "12345678_12345678-1234",    // wrong separator
        "12345678-12345678-12g4",    // contains a non-hex character
        "1234567/-12345678-1234",    // hides a '/'
    };
    for (const char *b : bad) {
        ASSERT_FALSE(chat_im::validFileId(b)) << "should reject: " << b;
    }
}

TEST(utils_validid, accepts_generated_ids) {
    ASSERT_TRUE(chat_im::validFileId("00000000-00000000-0000"));
    ASSERT_TRUE(chat_im::validFileId("deadbeef-cafebabe-ffff"));
}

// ------------------------------------------------------------ file round trip
// The payload must contain '\0' and 0xFF bytes: only then does this actually
// prove binary safety. Plain text would not catch code that treats binary
// content as a C string.
TEST(utils_file, roundtrip_binary_with_nul_bytes) {
    std::string data;
    for (int i = 0; i < 256; ++i) data.push_back(static_cast<char>(i));  // includes '\0' and 0xFF
    data += std::string("\0\0head\0tail\0", 12);
    data += data;  // make it a bit longer

    const std::string path = "./_ut_binary.dat";
    ASSERT_TRUE(chat_im::writeFile(path, data));

    std::string got;
    ASSERT_TRUE(chat_im::readFile(path, got));
    ASSERT_EQ(got.size(), data.size());
    ASSERT_TRUE(got == data) << "binary content differs after a round trip";

    std::filesystem::remove(path);
}

TEST(utils_file, roundtrip_empty_file) {
    const std::string path = "./_ut_empty.dat";
    ASSERT_TRUE(chat_im::writeFile(path, ""));
    std::string got = "dirty";
    ASSERT_TRUE(chat_im::readFile(path, got));
    ASSERT_TRUE(got.empty());
    std::filesystem::remove(path);
}

TEST(utils_file, read_missing_file_fails_gracefully) {
    std::string body;
    // Expect false rather than an exception or a crash. The ERROR line logged
    // below is expected output for this case.
    ASSERT_FALSE(chat_im::readFile("./_ut_no_such_file_xyz", body));
}

// --------------------------------------------------------- recursive mkdir
TEST(utils_dir, make_nested_dirs_and_idempotent) {
    const std::string dir = "./_ut_data/a3/f2";
    ASSERT_TRUE(chat_im::makeDirs(dir));
    ASSERT_TRUE(std::filesystem::is_directory(dir));
    ASSERT_TRUE(chat_im::makeDirs(dir));  // already existing must still succeed
    std::filesystem::remove_all("./_ut_data");
}

int main(int argc, char *argv[]) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}

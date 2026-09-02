// Local unit tests for the user service: no MySQL, no Redis, no Elasticsearch,
// no network, no SMS provider. Everything here is a pure function or an
// in-memory double, which is why the validation rules and the credential
// primitives were split out of the I/O code in the first place.
//
// Several cases below are REGRESSION tests: each one fails against the
// behaviour of the reference implementation this service replaces, and is
// labelled with what it guards.
#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

#include "base64.hpp"
#include "logger.hpp"
#include "password.hpp"
#include "sms.hpp"
#include "token.hpp"
#include "user_policy.hpp"

using namespace chat_im;

// ============================================================================
//  Password hashing
// ============================================================================

TEST(Password, RoundTrip) {
    const std::string encoded = hashPassword("correct horse battery staple");
    ASSERT_FALSE(encoded.empty());
    EXPECT_TRUE(verifyPassword("correct horse battery staple", encoded));
}

TEST(Password, WrongPasswordIsRejected) {
    const std::string encoded = hashPassword("hunter2hunter2");
    EXPECT_FALSE(verifyPassword("hunter2hunter3", encoded));
    EXPECT_FALSE(verifyPassword("", encoded));
    // A prefix must not pass: the comparison is over the derived key, not the
    // input, so truncation cannot help an attacker.
    EXPECT_FALSE(verifyPassword("hunter2hunter", encoded));
}

TEST(Password, StoredHashIsNotThePassword) {
    const std::string pw = "s3cret-passphrase";
    const std::string encoded = hashPassword(pw);
    EXPECT_EQ(encoded.find(pw), std::string::npos)
        << "the clear text must not appear anywhere in the stored value";
}

TEST(Password, SameInputHashesDifferentlyEveryTime) {
    // Distinct random salts, so two users with the same password do not share a
    // stored value and one rainbow table cannot serve both.
    const std::string a = hashPassword("identical-password");
    const std::string b = hashPassword("identical-password");
    EXPECT_NE(a, b);
    EXPECT_TRUE(verifyPassword("identical-password", a));
    EXPECT_TRUE(verifyPassword("identical-password", b));
}

// ★ REGRESSION -- guards the account takeover described in
// notes/microservices/13-user-diff.md.
//
// Accounts created by phone registration have no password. The reference stores
// NULL, returns "" from its accessor, and compares with `password != stored`,
// so submitting an empty password authenticates as any such user whose id is
// known. Here a row with no credential has no password that can ever match.
TEST(Password, AnEmptyStoredHashMatchesNothing) {
    EXPECT_FALSE(verifyPassword("", ""));
    EXPECT_FALSE(verifyPassword("anything", ""));
}

TEST(Password, MalformedStoredValuesAreRejectedNotTrusted) {
    // Every one of these must fail closed rather than throw or accept.
    const std::vector<std::string> bad = {
        "not-a-hash",
        "pbkdf2-sha256$",
        "pbkdf2-sha256$120000",
        "pbkdf2-sha256$120000$",
        "pbkdf2-sha256$abc$c2FsdA==$aGFzaA==",   // non-numeric iterations
        "pbkdf2-sha256$0$c2FsdA==$aGFzaA==",     // zero iterations
        "pbkdf2-sha256$-5$c2FsdA==$aGFzaA==",    // negative iterations
        "pbkdf2-sha256$120000$!!!!$aGFzaA==",    // salt not base64
        "pbkdf2-sha256$120000$c2FsdA==$short",   // digest wrong length
        "argon2id$v=19$m=65536$c2FsdA==$aGFzaA==",
    };
    for (const auto &b : bad) {
        EXPECT_FALSE(verifyPassword("anything", b)) << "accepted: " << b;
    }
}

TEST(Password, AbsurdIterationCountIsRefusedRatherThanHonoured) {
    // A stored value is normally trusted input, but it reaches this code from
    // the database and the database is reachable by other things. Honouring an
    // arbitrary cost lets one row turn a login into a denial of service.
    const std::string encoded =
        "pbkdf2-sha256$999999999$c2FsdHNhbHRzYWx0c2E=$" +
        detail::b64Encode(reinterpret_cast<const unsigned char *>(
                              "01234567890123456789012345678901"), 32);
    EXPECT_FALSE(verifyPassword("anything", encoded));
}

TEST(Password, AWeakerStoredCostIsFlaggedForUpgrade) {
    // Raising kPbkdf2Iterations does nothing on its own: existing rows keep
    // verifying against the value they were made with. This is what turns the
    // setting into one that is actually in force.
    const std::string cheap = hashPassword("legacy-password", 1000);
    EXPECT_TRUE(passwordNeedsRehash(cheap));
    EXPECT_FALSE(passwordNeedsRehash(hashPassword("current-password")));
    // A different algorithm must be migrated too, and unreadable values are not
    // "upgradeable" -- verifyPassword has already refused them.
    EXPECT_TRUE(passwordNeedsRehash("argon2id$v=19$m=65536$c2FsdA==$aGFzaA=="));
    EXPECT_FALSE(passwordNeedsRehash("pbkdf2-sha256$notanumber$a$b"));
}

TEST(Password, CostIsCarriedWithTheHashSoItCanBeRaisedLater) {
    // An old row hashed with a lower cost must keep verifying after the default
    // is raised; that is what makes migration possible without a flag day.
    const std::string cheap = hashPassword("legacy-password", 1000);
    ASSERT_NE(cheap.find("$1000$"), std::string::npos);
    EXPECT_TRUE(verifyPassword("legacy-password", cheap));
}

// ============================================================================
//  Session tokens
// ============================================================================

TEST(Token, ShapeIsHexAndFixedLength) {
    const std::string t = secureToken();
    EXPECT_EQ(t.size(), kTokenBytes * 2);
    for (char c : t) {
        EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) << t;
    }
}

// ★ REGRESSION -- the reference uses its uuid() for session ids, which is
// mt19937 plus a process-wide counter: ids minted close together differ only in
// their last four hex digits, so knowing one narrows the search for its
// neighbours to almost nothing.
TEST(Token, TokensDoNotShareAPredictablePrefix) {
    const std::string a = secureToken();
    const std::string b = secureToken();
    ASSERT_EQ(a.size(), b.size());
    size_t common = 0;
    while (common < a.size() && a[common] == b[common]) ++common;
    EXPECT_LT(common, size_t(8))
        << "consecutive tokens share a long prefix, which suggests a counter\n"
        << a << "\n" << b;
}

TEST(Token, TenThousandTokensAreAllDistinct) {
    std::set<std::string> seen;
    for (int i = 0; i < 10000; ++i) seen.insert(secureToken());
    EXPECT_EQ(seen.size(), size_t(10000));
}

// ============================================================================
//  Base64
// ============================================================================

TEST(Base64, SurvivesBinaryPayloads) {
    // Text-only round trips prove nothing: the bytes this actually carries are
    // a random salt and an HMAC digest, both of which contain NUL and 0xFF.
    std::string raw;
    for (int i = 0; i < 256; ++i) raw.push_back(static_cast<char>(i));
    const std::string enc =
        detail::b64Encode(reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
    std::vector<unsigned char> back;
    ASSERT_TRUE(detail::b64Decode(enc, back));
    ASSERT_EQ(back.size(), raw.size());
    EXPECT_EQ(0, memcmp(back.data(), raw.data(), raw.size()));
}

TEST(Base64, PaddingLengthsAllRoundTrip) {
    for (size_t n = 1; n <= 6; ++n) {
        const std::string raw(n, '\xAB');
        const std::string enc = detail::b64Encode(
            reinterpret_cast<const unsigned char *>(raw.data()), raw.size());
        std::vector<unsigned char> back;
        ASSERT_TRUE(detail::b64Decode(enc, back)) << "n=" << n;
        EXPECT_EQ(std::string(back.begin(), back.end()), raw) << "n=" << n;
    }
}

TEST(Base64, MalformedInputIsRejected) {
    std::vector<unsigned char> out;
    EXPECT_FALSE(detail::b64Decode("", out));
    EXPECT_FALSE(detail::b64Decode("abc", out));       // not a multiple of 4
    EXPECT_FALSE(detail::b64Decode("ab!d", out));      // outside the alphabet
    EXPECT_FALSE(detail::b64Decode("a===", out));      // over-padded
    EXPECT_FALSE(detail::b64Decode("ab=c", out));      // data after padding
    EXPECT_FALSE(detail::b64Decode("=abc", out));
}

// ============================================================================
//  Validation -- username and password policy
// ============================================================================

TEST(Policy, UsernameAcceptsOrdinaryLoginNames) {
    EXPECT_TRUE(validUsername("joey"));
    EXPECT_TRUE(validUsername("joey_2026"));
    EXPECT_TRUE(validUsername("a-b"));
    EXPECT_TRUE(validUsername(std::string(kMaxUsernameLen - 1, 'a') + "z"));
}

TEST(Policy, UsernameRejectsAmbiguousOrHostileForms) {
    EXPECT_FALSE(validUsername(""));
    EXPECT_FALSE(validUsername("ab"));                                  // too short
    EXPECT_FALSE(validUsername(std::string(kMaxUsernameLen + 1, 'a')));  // too long
    EXPECT_FALSE(validUsername("12345"));      // all digits: reads like a user id
    EXPECT_FALSE(validUsername("joey smith")); // space
    EXPECT_FALSE(validUsername("joey@host"));
    EXPECT_FALSE(validUsername("用户名"));      // login ids stay ASCII
    EXPECT_FALSE(validUsername("joey\n"));
}

// ★ REGRESSION -- the reference's per-character check is written with strict
// inequalities (`c > 'a' && c < 'z'`), so the six boundary characters a, z, A,
// Z, 0 and 9 are rejected as illegal. "abcdefgh" is not a valid password there.
TEST(Policy, PasswordBoundaryCharactersAreLegal) {
    EXPECT_TRUE(validPassword("azAZ0909"));
    EXPECT_TRUE(validPassword("aaaaaaaa"));
    EXPECT_TRUE(validPassword("zzzzzzzz"));
    EXPECT_TRUE(validPassword("00000000"));
    EXPECT_TRUE(validPassword("99999999"));
}

TEST(Policy, PasswordAcceptsPassphrasesAndSymbols) {
    // No composition rules: a long passphrase is stronger than "Passw0rd!" and
    // must not be refused for lacking a digit.
    EXPECT_TRUE(validPassword("correct horse battery staple"));
    EXPECT_TRUE(validPassword("!@#$%^&*()"));
    EXPECT_TRUE(validPassword("密码密码密码"));  // 18 bytes
}

TEST(Policy, PasswordEnforcesLengthBounds) {
    EXPECT_FALSE(validPassword(""));
    EXPECT_FALSE(validPassword("short7c"));                              // 7 bytes
    EXPECT_TRUE(validPassword(std::string(kMinPasswordLen, 'a')));
    EXPECT_TRUE(validPassword(std::string(kMaxPasswordBytes, 'a')));
    // Unbounded input would let a caller choose how much PBKDF2 work to buy.
    EXPECT_FALSE(validPassword(std::string(kMaxPasswordBytes + 1, 'a')));
}

TEST(Policy, PasswordRejectsEmbeddedNul) {
    std::string pw = "abcdefgh";
    pw[3] = '\0';
    EXPECT_FALSE(validPassword(pw));
}

// ============================================================================
//  Validation -- UTF-8 aware fields
// ============================================================================

TEST(Utf8, CountsCodePointsNotBytes) {
    EXPECT_EQ(utf8Length(""), 0);
    EXPECT_EQ(utf8Length("abc"), 3);
    EXPECT_EQ(utf8Length("昵称"), 2);        // 6 bytes
    EXPECT_EQ(utf8Length("\xF0\x9F\x98\x80"), 1);  // U+1F600, 4 bytes
}

TEST(Utf8, RejectsMalformedSequences) {
    EXPECT_LT(utf8Length("\xC3"), 0);              // truncated 2-byte
    EXPECT_LT(utf8Length("\xE4\xB8"), 0);          // truncated 3-byte
    EXPECT_LT(utf8Length("\x80"), 0);              // stray continuation
    EXPECT_LT(utf8Length("\xC0\xAF"), 0);          // overlong '/'
    EXPECT_LT(utf8Length("\xED\xA0\x80"), 0);      // surrogate half
    EXPECT_LT(utf8Length("\xF5\x80\x80\x80"), 0);  // beyond U+10FFFF
}

TEST(Policy, NicknameAllowsEmojiAndChinese) {
    // The whole reason the schema and the connection are utf8mb4: MySQL's
    // "utf8" is utf8mb3 and cannot store a four-byte character at all.
    EXPECT_TRUE(validNickname("小明"));
    EXPECT_TRUE(validNickname("joey \xF0\x9F\x98\x80"));
    EXPECT_TRUE(validNickname(std::string("a")));
}

TEST(Policy, NicknameLengthIsMeasuredInCodePoints) {
    std::string thirty_two_chinese;
    for (int i = 0; i < 32; ++i) thirty_two_chinese += "中";  // 96 bytes
    EXPECT_TRUE(validNickname(thirty_two_chinese))
        << "a byte-based limit would reject this well within the column's capacity";
    EXPECT_FALSE(validNickname(thirty_two_chinese + "中"));
}

TEST(Policy, NicknameRejectsImpersonationAndLogForgery) {
    EXPECT_FALSE(validNickname(""));
    EXPECT_FALSE(validNickname(" alice"));   // renders the same as "alice"
    EXPECT_FALSE(validNickname("alice "));
    EXPECT_FALSE(validNickname("alice\nWARN fake log line"));
    EXPECT_FALSE(validNickname(std::string("ali\0ce", 6)));
    EXPECT_FALSE(validNickname("\xC3"));     // invalid UTF-8 -> MySQL errno 1366
}

TEST(Policy, DescriptionMayBeEmptyButIsBounded) {
    EXPECT_TRUE(validDescription(""));
    EXPECT_TRUE(validDescription("just here to chat"));
    EXPECT_TRUE(validDescription(std::string(kMaxDescriptionLen, 'x')));
    EXPECT_FALSE(validDescription(std::string(kMaxDescriptionLen + 1, 'x')));
    EXPECT_FALSE(validDescription("line\nbreak"));
    EXPECT_FALSE(validDescription("\xE4\xB8"));
}

TEST(Policy, PhoneAcceptsMainlandMobileNumbersOnly) {
    EXPECT_TRUE(validPhone("13800138000"));
    EXPECT_TRUE(validPhone("13000000000"));
    EXPECT_TRUE(validPhone("19999999999"));

    EXPECT_FALSE(validPhone(""));
    EXPECT_FALSE(validPhone("1885036876"));    // 10 digits
    EXPECT_FALSE(validPhone("138001380002"));  // 12 digits
    EXPECT_FALSE(validPhone("28850368761"));   // wrong leading digit
    EXPECT_FALSE(validPhone("12850368761"));   // second digit out of range
    EXPECT_FALSE(validPhone("1885036876a"));
    EXPECT_FALSE(validPhone("+8613800138000"));
}

TEST(Policy, SessionIdShapeIsCheckedBeforeTouchingRedis) {
    EXPECT_TRUE(validSessionId(secureToken()));
    EXPECT_FALSE(validSessionId(""));
    EXPECT_FALSE(validSessionId(std::string(kTokenBytes * 2, 'g')));  // not hex
    EXPECT_FALSE(validSessionId(std::string(kTokenBytes * 2 - 1, 'a')));
    EXPECT_FALSE(validSessionId(std::string(kTokenBytes * 2, 'A')));  // upper case
}

TEST(Policy, AvatarIdMustLookLikeAFileServiceId) {
    EXPECT_TRUE(validAvatarId(""));  // no avatar is a normal state
    EXPECT_TRUE(validAvatarId("0123abcd-01234567-0a1b"));
    EXPECT_FALSE(validAvatarId("../../etc/passwd"));
    EXPECT_FALSE(validAvatarId("not-an-id"));
}

TEST(Policy, SearchSizeMustBeBoundedByTheCaller) {
    // Elasticsearch defaults to ten results when size is omitted, silently.
    EXPECT_FALSE(validSearchSize(0));
    EXPECT_FALSE(validSearchSize(-1));
    EXPECT_TRUE(validSearchSize(1));
    EXPECT_TRUE(validSearchSize(kMaxSearchSize));
    EXPECT_FALSE(validSearchSize(kMaxSearchSize + 1));
}

TEST(Policy, SearchKeywordIsBoundedAndWellFormed) {
    EXPECT_TRUE(validSearchKeyword("joey"));
    EXPECT_TRUE(validSearchKeyword("小明"));
    EXPECT_FALSE(validSearchKeyword(""));
    EXPECT_FALSE(validSearchKeyword(std::string(kMaxSearchKeyword + 1, 'a')));
    EXPECT_FALSE(validSearchKeyword("a\nb"));
}

// ============================================================================
//  SMS double
// ============================================================================

// ★ REGRESSION -- the reference stores code_id -> code in Redis without the
// phone number, so a code obtained for one's own phone validates a login for
// anyone else's. The double models the property that makes that impossible:
// a code is only ever valid for the number it was issued to.
TEST(Sms, ACodeIsOnlyValidForThePhoneItWasSentTo) {
    FakeSmsVerifier sms;
    ASSERT_EQ(sms.request("13800138000"), SmsResult::Ok);
    const std::string code = sms.codeFor("13800138000");
    ASSERT_FALSE(code.empty());

    EXPECT_EQ(sms.verify("13000000000", code), SmsResult::Rejected)
        << "a code issued for one number must not authenticate another";
    EXPECT_EQ(sms.verify("13800138000", code), SmsResult::Ok);
}

TEST(Sms, ACodeIsConsumedByASuccessfulCheck) {
    FakeSmsVerifier sms;
    ASSERT_EQ(sms.request("13800138000"), SmsResult::Ok);
    const std::string code = sms.codeFor("13800138000");
    EXPECT_EQ(sms.verify("13800138000", code), SmsResult::Ok);
    EXPECT_EQ(sms.verify("13800138000", code), SmsResult::Rejected)
        << "replay must not succeed";
}

TEST(Sms, WrongAndEmptyCodesAreRejected) {
    FakeSmsVerifier sms;
    ASSERT_EQ(sms.request("13800138000"), SmsResult::Ok);
    EXPECT_EQ(sms.verify("13800138000", "000000"), SmsResult::Rejected);
    EXPECT_EQ(sms.verify("13800138000", ""), SmsResult::Rejected);
    EXPECT_EQ(sms.verify("13000000000", "123456"), SmsResult::Rejected)
        << "no code was ever issued";
}

TEST(Sms, ProviderFailuresArePropagatedNotSwallowed) {
    FakeSmsVerifier sms;
    sms.failRequests(true);
    EXPECT_EQ(sms.request("13800138000"), SmsResult::Unavailable);

    sms.failRequests(false);
    ASSERT_EQ(sms.request("13800138000"), SmsResult::Ok);
    sms.failVerify(true);
    // ★ An outage must NOT look like a wrong code: the caller has to be able to
    // tell the user something true, and a breaker has to be able to count it.
    EXPECT_EQ(sms.verify("13800138000", sms.codeFor("13800138000")),
              SmsResult::Unavailable);
}

int main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    chat_im::init_logger(false, "", 0);
    return RUN_ALL_TESTS();
}

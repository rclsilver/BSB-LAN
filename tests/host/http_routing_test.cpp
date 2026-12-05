// Classification of request lines read while the main loop is busy, and the
// Basic-auth header check shared with the main request handler.
//
// The classification only picks out the few requests that may be served
// during a bus wait. It never rejects anything: whatever it does not
// recognise is queued, and the main loop then applies its own checks (IPWE,
// favicon, 401, passkey) exactly as today. A misclassification towards Queue
// only delays a request; one towards the whitelist would bypass those checks.
#include "HttpQueue/HttpRouting.h"
#include "test.h"

#include <string.h>

namespace {

const char kKey[] = "1234";
const char kUserPass64[] = "dXNlcjpwYXNz";  // base64("user:pass")

HttpRoute classify(const char* line, const char* passkey = "", bool dumpActive = false) {
  return classifyRequestLine(line, strlen(line), passkey, dumpActive);
}

}  // namespace

TEST(get_jl_is_json_config) {
  CHECK_EQ(classify("GET /JL HTTP/1.1\r\n"), HttpRoute::JsonConfig);
}

TEST(head_jv_is_json_version) {
  CHECK_EQ(classify("HEAD /JV HTTP/1.1\r\n"), HttpRoute::JsonVersion);
  CHECK_EQ(classify("GET /JV HTTP/1.1\r\n"), HttpRoute::JsonVersion);
}

TEST(post_jl_is_queued) {
  // A POST carries a body the whitelist does not read: the main loop owns it.
  CHECK_EQ(classify("POST /JL HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("PUT /JV HTTP/1.1\r\n"), HttpRoute::Queue);
  // Methods are case-sensitive (RFC 9110).
  CHECK_EQ(classify("get /JL HTTP/1.1\r\n"), HttpRoute::Queue);
}

TEST(jl_with_suffix_is_queued) {
  // /JL=... and the like are other commands, handled by the main loop.
  CHECK_EQ(classify("GET /JL=1 HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("GET /JLx HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("GET /JL/ HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("GET /JV?x HTTP/1.1\r\n"), HttpRoute::Queue);
}

TEST(passkey_is_required_and_stripped) {
  CHECK_EQ(classify("GET /1234/JL HTTP/1.1\r\n", kKey), HttpRoute::JsonConfig);
  CHECK_EQ(classify("HEAD /1234/JV HTTP/1.1\r\n", kKey), HttpRoute::JsonVersion);
  // Without the right key, the main loop closes the connection silently: the
  // whitelist must never answer instead.
  CHECK_EQ(classify("GET /JL HTTP/1.1\r\n", kKey), HttpRoute::Queue);
  CHECK_EQ(classify("GET /9999/JL HTTP/1.1\r\n", kKey), HttpRoute::Queue);
  CHECK_EQ(classify("GET /1234 HTTP/1.1\r\n", kKey), HttpRoute::Queue);
  CHECK_EQ(classify("GET /1234/ HTTP/1.1\r\n", kKey), HttpRoute::Queue);
  CHECK_EQ(classify("GET /12/JL HTTP/1.1\r\n", kKey), HttpRoute::Queue);
}

TEST(passkey_prefix_of_path_segment_is_queued) {
  // Today's main loop only compares strlen(PASSKEY) bytes of the first
  // segment, so it accepts /123/JL for the key "12". The whitelist requires
  // the exact segment and leaves that case to the main loop.
  CHECK_EQ(classify("GET /123/JL HTTP/1.1\r\n", "12"), HttpRoute::Queue);
}

TEST(empty_passkey_means_no_key_segment) {
  CHECK_EQ(classify("GET /JL HTTP/1.1\r\n", ""), HttpRoute::JsonConfig);
  // Without a key, "/1234/JL" is not /JL for the main loop either.
  CHECK_EQ(classify("GET /1234/JL HTTP/1.1\r\n", ""), HttpRoute::Queue);
}

TEST(dumpstate_only_while_active) {
  // Outside a /QD dump, /dumpstate is an ordinary request for the main loop.
  CHECK_EQ(classify("GET /dumpstate HTTP/1.1\r\n", "", false), HttpRoute::Queue);
  CHECK_EQ(classify("GET /dumpstate HTTP/1.1\r\n", "", true), HttpRoute::DumpStatus);
}

TEST(dumpstate_ignores_passkey) {
  // The web interface polls /dumpstate without the key (html_strings.h), and
  // handleDumpStatusClient() has always served it that way.
  CHECK_EQ(classify("GET /dumpstate HTTP/1.1\r\n", kKey, true), HttpRoute::DumpStatus);
}

TEST(dumpstate_keeps_the_exact_upstream_prefix) {
  // handleDumpStatusClient() accepts a line only if it starts with the 15
  // bytes "GET /dumpstate ": GET only, and a space right after the path.
  CHECK_EQ(classify("HEAD /dumpstate HTTP/1.1\r\n", "", true), HttpRoute::Queue);
  CHECK_EQ(classify("GET /dumpstate\r\n", "", true), HttpRoute::Queue);
  CHECK_EQ(classify("GET /dumpstate?x=1 HTTP/1.1\r\n", "", true), HttpRoute::Queue);
}

TEST(other_paths_are_queued) {
  CHECK_EQ(classify("GET /JQ=8700 HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("GET / HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("GET /favicon.ico HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify("GET /ipwe.cgi HTTP/1.1\r\n"), HttpRoute::Queue);
  // /JI is not whitelisted: on a Due with an SD card it can walk the whole FAT.
  CHECK_EQ(classify("GET /JI HTTP/1.1\r\n"), HttpRoute::Queue);
  CHECK_EQ(classify(""), HttpRoute::Queue);
  CHECK_EQ(classify("\r\n"), HttpRoute::Queue);
}

TEST(jl_without_http_version_is_json_config) {
  // A bare "GET /JL" line (HTTP/0.9 style) is served as /JL by the main loop.
  CHECK_EQ(classify("GET /JL\r\n"), HttpRoute::JsonConfig);
  CHECK_EQ(classify("GET /JL\n"), HttpRoute::JsonConfig);
}

TEST(line_is_read_only_up_to_len) {
  // The reception buffer is not NUL-terminated and may still hold bytes of an
  // earlier request after len: they are not part of this request.
  const char noTerminator[] = {'G', 'E', 'T', ' ', '/', 'J', 'V'};
  CHECK_EQ(classifyRequestLine(noTerminator, sizeof(noTerminator), "", false), HttpRoute::JsonVersion);
  const char stale[] = "GET /JLx HTTP/1.1\r\n";
  CHECK_EQ(classifyRequestLine(stale, 7, "", false), HttpRoute::JsonConfig);
  const char staleDump[] = "GET /dumpstate HTTP/1.1\r\n";
  CHECK_EQ(classifyRequestLine(staleDump, 14, "", true), HttpRoute::Queue);
}

TEST(line_truncated_in_path_is_queued) {
  const char line[] = "GET /JL HTTP/1.1\r\n";
  CHECK_EQ(classifyRequestLine(line, 6, "", false), HttpRoute::Queue);  // "GET /J"
  CHECK_EQ(classifyRequestLine(line, 4, "", false), HttpRoute::Queue);  // "GET "
  CHECK_EQ(classifyRequestLine(line, 2, "", false), HttpRoute::Queue);  // "GE"
  // The key is only checked within len, even if the rest is in the buffer.
  const char keyed[] = "GET /1234/JL HTTP/1.1\r\n";
  CHECK_EQ(classifyRequestLine(keyed, 8, kKey, false), HttpRoute::Queue);   // "GET /123"
  CHECK_EQ(classifyRequestLine(keyed, 10, kKey, false), HttpRoute::Queue);  // "GET /1234/"
}

TEST(authorization_header_matches) {
  CHECK(headerLineGrantsBasicAuth("Authorization: Basic dXNlcjpwYXNz\r\n", kUserPass64));
}

TEST(lowercase_authorization_matches) {
  // Header names are case-insensitive and some clients send them lowercase.
  CHECK(headerLineGrantsBasicAuth("authorization: Basic dXNlcjpwYXNz\r\n", kUserPass64));
}

TEST(wrong_credentials_are_rejected) {
  CHECK(!headerLineGrantsBasicAuth("Authorization: Basic d3Jvbmc6cGFzcw==\r\n", kUserPass64));
  CHECK(!headerLineGrantsBasicAuth("Authorization: Basic \r\n", kUserPass64));
}

TEST(other_header_is_rejected) {
  // The credentials alone, outside a Basic Authorization header, grant nothing.
  CHECK(!headerLineGrantsBasicAuth("X-Token: dXNlcjpwYXNz\r\n", kUserPass64));
  CHECK(!headerLineGrantsBasicAuth("Authorization: Bearer dXNlcjpwYXNz\r\n", kUserPass64));
  CHECK(!headerLineGrantsBasicAuth("Host: 192.168.1.10\r\n", kUserPass64));
}

TEST(empty_expected_credentials_never_match) {
  // Today's check only runs when USER_PASS is set: an empty expected string
  // must not turn any Basic header into a valid login.
  CHECK(!headerLineGrantsBasicAuth("Authorization: Basic \r\n", ""));
  CHECK(!headerLineGrantsBasicAuth("Authorization: Basic d3Jvbmc6cGFzcw==\r\n", ""));
}

/* The browser's addresses (user/apps/browser/url.c): what a person typed, and
   when it becomes https. */
#include "unit.h"
#include "../../user/apps/browser/url.c"

static void typed(const char *text, const char *want, bool want_guessed) {
    char out[URL_MAX] = "";
    bool guessed = false;
    CHECK(url_typed(text, out, &guessed));
    CHECK_TEXT(out, want);
    CHECK_INT(guessed, want_guessed);
}

TEST(url_typed) {
    typed("example.com", "https://example.com/", true);
    typed("example.com/a?b:c", "https://example.com/a?b:c", true);
    typed("3com.com", "https://3com.com/", true);
    typed("http://example.com/", "http://example.com/", false);
    typed("HTTPS://example.com/x/../y", "HTTPS://example.com/y", false);
    typed("10.0.2.2", "http://10.0.2.2/", false);
    typed("10.0.2.2/a", "http://10.0.2.2/a", false);
    typed("example.com:8080", "http://example.com:8080/", false);
    typed("localhost", "http://localhost/", false);
    typed("localhost.example.com", "https://localhost.example.com/", true);
    typed("/www/index.html", "file:///www/index.html", false);
}

TEST(url_parts) {
    struct url url;
    char out[URL_MAX];
    CHECK(url_parse("https://example.com/", &url));
    CHECK_INT(url.port, 443);
    CHECK(url_parse("http://example.com/", &url));
    CHECK_INT(url.port, 80);
    CHECK(url_parse("https://example.com:8443/", &url));
    CHECK_INT(url.port, 8443);
    CHECK(!url_parse("https://user@example.com/", &url));
    CHECK(url_with_scheme("http://example.com:80/a#b", "https", out));
    CHECK_TEXT(out, "https://example.com/a#b");
    CHECK(url_join("https://example.com/a/b", "//other.org/c", out));
    CHECK_TEXT(out, "https://other.org/c");
}

// SPDX-License-Identifier: Apache-2.0
#include <string.h>

#include "app_net.h"
#include "test_util.h"

static void test_wifi_text(void)
{
    char out[64];
    CHECK(app_net_wifi_qr("Mosaico-AB12", "pass", out, sizeof(out)) == ESP_OK);
    CHECK(strcmp(out, "WIFI:T:WPA;S:Mosaico-AB12;P:pass;;") == 0);
}

static void test_wifi_text_escapes_special_characters(void)
{
    char out[64];
    CHECK(app_net_wifi_qr("a;b,c\\d\"e:f", "x;y", out, sizeof(out)) == ESP_OK);
    CHECK(strcmp(out, "WIFI:T:WPA;S:a\\;b\\,c\\\\d\\\"e\\:f;P:x\\;y;;") == 0);
}

static void test_page_address_carries_the_pin(void)
{
    char out[64];
    CHECK(app_net_page_qr("192.168.4.1", "000042", out, sizeof(out)) == ESP_OK);
    CHECK(strcmp(out, "http://192.168.4.1/#pin=000042") == 0);
}

static void test_buffers_must_hold_the_whole_text(void)
{
    static const char wifi[] = "WIFI:T:WPA;S:a\\;b;P:pass;;";
    static const char page[] = "http://10.0.0.2/#pin=123456";
    char out[64];
    CHECK(app_net_wifi_qr("a;b", "pass", out, sizeof(wifi)) == ESP_OK);
    CHECK(strcmp(out, wifi) == 0);
    CHECK(app_net_page_qr("10.0.0.2", "123456", out, sizeof(page)) == ESP_OK);
    CHECK(strcmp(out, page) == 0);
    /* Every shorter size fails, writes no further and leaves no partial secret. */
    for (size_t cap = 1; cap < sizeof(wifi); cap++) {
        char small[sizeof(wifi) - 1];
        CHECK(app_net_wifi_qr("a;b", "pass", small + sizeof(small) - cap, cap) ==
              ESP_ERR_INVALID_SIZE);
        CHECK(small[sizeof(small) - cap] == '\0');
    }
    for (size_t cap = 1; cap < sizeof(page); cap++) {
        char small[sizeof(page) - 1];
        CHECK(app_net_page_qr("10.0.0.2", "123456", small + sizeof(small) - cap, cap) ==
              ESP_ERR_INVALID_SIZE);
        CHECK(small[sizeof(small) - cap] == '\0');
    }
}

static void test_missing_arguments_are_rejected(void)
{
    char out[64];
    CHECK(app_net_wifi_qr(NULL, "p", out, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_wifi_qr("s", NULL, out, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_wifi_qr("s", "p", NULL, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_wifi_qr("s", "p", out, 0) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_page_qr(NULL, "1", out, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_page_qr("1.2.3.4", NULL, out, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_page_qr("1.2.3.4", "1", NULL, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_net_page_qr("1.2.3.4", "1", out, 0) == ESP_ERR_INVALID_ARG);
}

int main(void)
{
    RUN_TEST(test_wifi_text);
    RUN_TEST(test_wifi_text_escapes_special_characters);
    RUN_TEST(test_page_address_carries_the_pin);
    RUN_TEST(test_buffers_must_hold_the_whole_text);
    RUN_TEST(test_missing_arguments_are_rejected);
    return 0;
}

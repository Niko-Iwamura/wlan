#include "model.h"
#include <stdio.h>
#include <string.h>

static int failures;

static void check_vendor(const char *mac, const char *expected, const char *label) {
    gchar *actual = resolve_vendor(mac);
    if (g_strcmp0(actual, expected) != 0) {
        fprintf(stderr, "FAIL: %s: %s -> %s (expected %s)\n",
                label, mac, actual, expected);
        failures++;
    } else {
        fprintf(stderr, "ok: %s\n", label);
    }
    g_free(actual);
}

int main(void) {
    check_vendor("CC:32:E5:2B:6C:1F", "TP-LINK TECHNOLOGIES CO.,LTD.",
                 "MA-L 24-bit OUI");
    check_vendor("48:29:E4:00:00:00", "AO",
                 "existing 48:29:E4 IEEE registrant remains intact");
    check_vendor("C8:5C:E2:70:00:00", "SYNERGY SYSTEMS AND SOLUTIONS",
                 "MA-M 28-bit assignment");
    check_vendor("70:B3:D5:A3:30:00", "TIAMA",
                 "MA-S 36-bit assignment overrides its MA-L parent");
    check_vendor("40:D8:55:0D:70:00", "Avant Technologies",
                 "legacy IAB 36-bit assignment");
    check_vendor("02:5C:E2:70:00:00",
                 "Randomized MAC (locally administered)",
                 "locally administered address is not attributed");

    if (failures) {
        fprintf(stderr, "\n%d OUI lookup test(s) failed\n", failures);
        return 1;
    }
    fprintf(stderr, "\nAll IEEE MAC registrant lookup tests passed\n");
    return 0;
}

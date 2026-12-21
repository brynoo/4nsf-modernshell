/* Feeds the real-unit AppCom capture of 4nsf-devkit (tools/samples/appcom-unit-capture.txt)
 * through appcom_handle and prints every state change. Usage: appcom_test <capture file> */
#include "../src/appcom.h"
#include "../src/ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int platform_command(int cmd) { (void)cmd; return 1; }
ui_state_t ui;   /* the test needs only the state, not the screens */

static int hexval(int c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

int main(int argc, char **argv)
{
    static char line[20000];
    static uint8_t buf[9000];
    int counts[64] = { 0 }, total = 0, understood = 0, k;
    FILE *f;

    if (argc != 2 || !(f = fopen(argv[1], "r"))) { fprintf(stderr, "usage: appcom_test <capture>\n"); return 2; }
    memset(&ui, 0, sizeof ui);
    ui.media_source = -1;
    while (fgets(line, sizeof line, f)) {
        char *hex;
        long tick;
        int port, len, n, id;
        if (line[0] == '#' || sscanf(line, "%ld %d %d", &tick, &port, &len) != 3) continue;
        hex = strrchr(line, ' ') + 1;
        for (n = 0; hex[2 * n] && hex[2 * n + 1] && hex[2 * n] != '\n' && n < (int)sizeof buf; n++)
            buf[n] = (uint8_t)(hexval(hex[2 * n]) << 4 | hexval(hex[2 * n + 1]));
        total++;
        if (appcom_handle(buf, n, &id))
            printf("tick %8ld  msg %-5d -> phone %d, temp '%s', source %d, gps %d\n",
                   tick, id, ui.phone_state, ui.temp_text, ui.media_source, ui.gps_state);
        if (id >= 0) {
            understood++;
            if (id < 64) counts[id]++;
        }
    }
    printf("\n%d datagrams, %d with a readable message id\n", total, understood);
    for (k = 0; k < 64; k++)
        if (counts[k]) printf("  msg %2d: %d\n", k, counts[k]);
    return understood == total ? 0 : 1;
}

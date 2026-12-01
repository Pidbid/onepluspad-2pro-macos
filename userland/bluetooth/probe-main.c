// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdio.h>
#include <string.h>
#include "ErhaiBLE.h"

int piano_discovery_main(int argc, const char *argv[]);

int main(int argc, const char *argv[])
{
    if (argc > 1 && (!strcmp(argv[1], "--le-list") || !strcmp(argv[1], "--le-connect") ||
                     !strcmp(argv[1], "--le-read")))
        return erhai_ble_main(argc, argv);
    if (argc < 2 || !strcmp(argv[1], "--help")) {
        fputs("usage: piano-bt-probe --status | --scan SECONDS | --le-list SECONDS |\n"
              "       --le-connect DEVICE_UUID SECONDS |\n"
              "       --le-read DEVICE_UUID SERVICE_UUID CHARACTERISTIC_UUID SECONDS\n", stderr);
        return argc < 2 ? 2 : 0;
    }
    return piano_discovery_main(argc, argv);
}

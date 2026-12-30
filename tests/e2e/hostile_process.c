// SPDX-License-Identifier: Apache-2.0
#include <sys/prctl.h>
#include <unistd.h>

int main(void) {
    // Deliberately include an OSC 52 introducer in the process comm field.
    // Linux limits this field to 15 bytes plus NUL; this payload is 11 bytes.
    static const char hostile_name[] = "evil\033]52;c;";
    if (prctl(PR_SET_NAME, hostile_name, 0, 0, 0) != 0) {
        return 1;
    }
    for (;;) {
        sleep(1);
    }
}

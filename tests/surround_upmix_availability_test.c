#include "../moonlight-common-c/src/SurroundUpmixAvailability.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(!MoonlightIsSurroundUpmixAvailable(0, 6, 6));
    assert(!MoonlightIsSurroundUpmixAvailable(1, 2, 2));
    assert(!MoonlightIsSurroundUpmixAvailable(1, 2, 6));
    assert(!MoonlightIsSurroundUpmixAvailable(1, 6, 2));
    assert(!MoonlightIsSurroundUpmixAvailable(1, 4, 6));
    assert(!MoonlightIsSurroundUpmixAvailable(1, 6, 4));
    assert(MoonlightIsSurroundUpmixAvailable(1, 6, 6));
    assert(MoonlightIsSurroundUpmixAvailable(1, 6, 8));
    assert(MoonlightIsSurroundUpmixAvailable(1, 8, 6));
    assert(MoonlightIsSurroundUpmixAvailable(1, 8, 8));

    puts("PASS: shared surround-upmix availability policy");
    return 0;
}

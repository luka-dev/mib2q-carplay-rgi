#include <stdio.h>
#include <unistd.h>

int main(void)
{
    /* Qualcomm's component loader uses uname().machine to choose its ASIC library. */
    char machine[] = "APQ8064_65536_MMX2_Rev:1";
    if (!confstr(_CS_SET + _CS_MACHINE, machine, 0)) {
        perror("configuring MU1316 machine name");
        return 1;
    }
    execl("/mnt/app/armle/bin/videoCore", "videoCore", (char *)0);
    perror("starting MU1316 videoCore");
    return 1;
}

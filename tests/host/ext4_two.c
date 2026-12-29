/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ext4_two partition path-a path-b error: with a open to be read, opening b to be written must fail with that text. */
#define main wvdtest_main
#include "wvdtest.c"
#undef main

/* The files stay open to the end. */
const char *__asan_default_options(void) { return "detect_leaks=0"; }

int main(int argc, char **argv)
{
    void *open = NULL;
    wvd_source *part, *a, *b;
    int r;

    CHECK(argc == 5);
    arg_writable = true;
    part = file_open(argv[1]);
    CHECK(part);
    part->shared = &open;
    CHECK(!wvd_fs_open_file(part, NULL, argv[2], false, &a));
    r = wvd_fs_open_file(part, NULL, argv[3], true, &b);
    if (strcmp(wvd_strerror(r), argv[4]))
        fprintf(stderr, "got \"%s\"\n", wvd_strerror(r));
    return strcmp(wvd_strerror(r), argv[4]) != 0;
}

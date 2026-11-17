/* voc_dump.c — the vocal net over a raw float32 stereo stream, one row per run (vocnet_blob.py parity).
 *   voc_dump net.bin in.f32 rows.f32 */
#include "scene_voc.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    static struct scene_voc v;
    static float in[SMASK_HOP * 2], row[SMASK_BINS];
    FILE *f, *o;
    void *blob;
    long n;
    int had = 0, k = 0;

    if (argc != 4 || !(f = fopen(argv[1], "rb"))) return 2;
    fseek(f, 0, SEEK_END); n = ftell(f); rewind(f);
    blob = malloc((size_t)n);
    if (fread(blob, 1, (size_t)n, f) != (size_t)n || scene_voc_init(&v, blob, (size_t)n)) { fprintf(stderr, "bad blob (%ld bytes, want %d)\n", n, (int)SVOC_BLOB_BYTES); return 1; }
    fclose(f);
    scene_voc_set_level_ref(&v, 0.0f);                     /* the torch net has no level stage */
    if (!(f = fopen(argv[2], "rb")) || !(o = fopen(argv[3], "wb"))) return 2;
    while (fread(in, sizeof in, 1, f) == 1) {
        const int have = scene_voc_control(&v, in, row);
        if (have && (!had || k % v.stride == 0)) fwrite(row, sizeof row, 1, o);   /* the fresh rows only */
        if (have) { had = 1; k++; }
    }
    fclose(o);
    return 0;
}

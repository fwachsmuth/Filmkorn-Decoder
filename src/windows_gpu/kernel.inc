// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
KERNEL void decodeFilm(FilmParams k, GLOBAL const unsigned* src, GLOBAL unsigned* result,
                       GLOBAL const float* grid, GLOBAL const double* axes, GLOBAL FilmStatus* retry)
{
    unsigned i=THREAD_INDEX;
    if (i>=(unsigned)(k.width*k.height)) return;
    int row=i/k.width, x=i%k.width;
    size_t s=(size_t)row*k.pitch+4*x;
    float rgb[3];
    for (int c=0;c<3;++c) rgb[c]=TO_FLOAT(src[s+c]);
    if (!processFilm(&k,grid,axes,x,k.height-1-row,rgb)) {
        unsigned slot=RESERVE(&retry->count);
        if (slot<FILM_REPAIRS) {
            retry->data[slot].index=i;
            for (int c=0;c<4;++c) retry->data[slot].rgba[c]=src[s+c];
        }
        return;
    }
    for (int c=0;c<3;++c) result[4*i+c]=TO_UINT(rgb[c]);
    result[4*i+3]=src[s+3];
}

KERNEL void patchFilm(GLOBAL unsigned* result, GLOBAL const FilmStatus* status)
{
    unsigned i=THREAD_INDEX;
    if (i>=status->count) return;
    unsigned d=4*status->data[i].index;
    for (int c=0;c<4;++c) result[d+c]=status->data[i].rgba[c];
}

// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
#ifndef FILMKORN_GPU_PARAMETERS
#define FILMKORN_GPU_PARAMETERS
// Fixed-width fields shared across the C++ host, CUDA and OpenCL C.
typedef struct {
    int width, height, pitch, windowX, windowY;
    int left, top, right, bottom;
    int x0, y0, x1, y1;
    int decode, matrix, mode, gridWidth, gridHeight;
    int negative, photographic, mono, toe, reversal, encode;
    int curves, curveOffset;
    float scale, offset[3], coefficient[9];
    float base[3], gammaValue[3], normalization[3], minimum[3], weight[3];
    float gate[3], black, gain, floorStep;
} FilmParams;

// The upper 16 bits of a positive normal float give 128 bins per stop.
#define FILM_INPUT 1024
#define FILM_FIRST ((127-16)*128)
#define FILM_INVERSE (20*128)
#define FILM_START ((127-9)*128)
#define FILM_OUTPUT (57*128)

#define FILM_REPAIRS 512
typedef struct {
    unsigned index;
    unsigned rgba[4];
} FilmRepair;
typedef struct {
    unsigned count;
    FilmRepair data[FILM_REPAIRS];
} FilmStatus;
#endif

// GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
// Plain scalar layout shared by Objective-C++ and MSL. All fields are 32 bits.
struct KernelParams {
    int width, height, srcStride, dstStride; // strides in uints
    int srcX, srcY, dstX, dstY, traceRejections;
    int x1, y1, x2, y2;           // OFX output window
    int left, top, right, bottom; // picture, top-down
    int operation, mode, mono, toe, simpleReconstruction, decodeInput;
    int supportLeft, supportTop, supportRight, supportBottom;
    int photographic, converting, prepared, intermediate;
    int gridWidth, gridHeight, first, count;
    float scale, base[3], gamma[3], normalization[3], minimum[3], weight[3];
    int reversal;
    float gate[3], black, gain;
    float toeUpper[3][10], toeLower[3][10];
};
struct GridCoordinate {
    int cell;
    float fraction, residual;
};
struct Repair {
    unsigned int index;
    unsigned int rgba[4];
};
enum : unsigned int { repairCapacity = 16384 };

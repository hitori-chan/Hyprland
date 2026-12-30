// BT.2390's EETF on PQ-encoded intensities: nothing changes up to the knee, a Hermite spline takes the rest to dstPeak at srcPeak.
// Its black level lift is left out: the panel's black is 0 (BT.2390's step for a minimum luminance above it).
// The common subset of GLSL and C++: the unit tests build this file too.
float eetf(float intensity, float srcPeak, float dstPeak) {
    float dst  = dstPeak / srcPeak;
    float knee = 1.5 * dst - 0.5;
    float x    = intensity / srcPeak;
    if (x <= knee)
        return intensity;
    if (x >= 1.0)
        return dstPeak;

    float t  = (x - knee) / (1.0 - knee);
    float t2 = t * t;
    float t3 = t2 * t;
    return srcPeak * ((2.0 * t3 - 3.0 * t2 + 1.0) * knee + (t3 - 2.0 * t2 + t) * (1.0 - knee) + (3.0 * t2 - 2.0 * t3) * dst);
}

#pragma once
#include <math.h>
#include <float.h>

#ifdef __cplusplus
#include <cmath>
#define PX4_ISFINITE(x) std::isfinite(x)
#else
#define PX4_ISFINITE(x) isfinite(x)
#endif

#ifndef M_PI_F
#define M_PI_F 3.14159265358979323846f
#endif
#ifndef M_PI_2_F
#define M_PI_2_F 1.57079632679489661923f
#endif
#ifndef M_PI_4_F
#define M_PI_4_F 0.78539816339744830962f
#endif
#ifndef M_TWOPI_F
#define M_TWOPI_F 6.28318530717958647692f
#endif
#ifndef M_1_PI_F
#define M_1_PI_F 0.31830988618379067154f
#endif
#ifndef M_2_PI_F
#define M_2_PI_F 0.63661977236758134308f
#endif
#ifndef M_SQRT2_F
#define M_SQRT2_F 1.41421356237309504880f
#endif
#ifndef M_SQRT1_2_F
#define M_SQRT1_2_F 0.70710678118654752440f
#endif
#ifndef M_E_F
#define M_E_F 2.71828182845904523536f
#endif
#ifndef M_DEG_TO_RAD_F
#define M_DEG_TO_RAD_F 0.01745329251994329577f
#endif
#ifndef M_RAD_TO_DEG_F
#define M_RAD_TO_DEG_F 57.2957795130823208768f
#endif
#ifndef M_DEG_TO_RAD
#define M_DEG_TO_RAD 0.017453292519943295
#endif
#ifndef M_RAD_TO_DEG
#define M_RAD_TO_DEG 57.295779513082323
#endif
#define PX4_OK 0
#define PX4_ERROR (-1)

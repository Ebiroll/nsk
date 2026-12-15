/* <complex.h>, as much of it as Acconeer's A121 library and its examples
 * use: float only. The functions are in a121_nsk.c. NSK's C library has no
 * complex numbers of its own. */
#pragma once
#define complex     _Complex
#define _Complex_I  (__extension__ 1.0fi)
#define I           _Complex_I
float crealf(float complex z);
float cimagf(float complex z);
float cabsf(float complex z);
float cargf(float complex z);
float complex conjf(float complex z);
float complex cexpf(float complex z);

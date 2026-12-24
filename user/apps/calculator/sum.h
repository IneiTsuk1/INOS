/* What a sum comes to. */
#pragma once

/* + - * / ^ % ! ( ), names such as sqrt, sin and pi, and `ans`: the answer
   before. × ÷ − √ and π are the same as * / - sqrt and pi. Angles are in
   radians, or in degrees. NULL, or what is wrong. */
const char *sum_of(const char *text, double before, int degrees, double *out);

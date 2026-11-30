// CORE-MATH and the exact x87/SSE conversion paths use C23's roundeven(),
// which the UCRT does not provide. Round halfway cases to the nearest even
// integer independently of the current rounding mode, as C23 specifies.

#include <math.h>

double roundeven(double x) {
  const double f = floor(x);
  const double d = x - f;
  if (d < 0.5) return f;
  if (d > 0.5) return f + 1.0;
  return fmod(f, 2.0) == 0.0 ? f : f + 1.0;
}

float roundevenf(float x) {
  const float f = floorf(x);
  const float d = x - f;
  if (d < 0.5f) return f;
  if (d > 0.5f) return f + 1.0f;
  return fmodf(f, 2.0f) == 0.0f ? f : f + 1.0f;
}

/* Unit conversions (standard definitions). */
#ifndef KESTREL_UNITS_H
#define KESTREL_UNITS_H

static inline double kl_c_to_f(double c) { return c * 9.0 / 5.0 + 32.0; }
static inline double kl_cdiff_to_fdiff(double c) { return c * 9.0 / 5.0; }
static inline double kl_m_to_ft(double m) { return m / 0.3048; }
static inline double kl_ft_to_m(double ft) { return ft * 0.3048; }
static inline double kl_hpa_to_inhg(double hpa) { return hpa / 33.8638866667; }
static inline double kl_gkg_to_grlb(double gkg) { return gkg * 7.0; } /* 7000 gr/lb */

#endif

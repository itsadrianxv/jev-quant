#include "ctp_mapping.h"
// Trading::Ctp::price and Trading::Ctp::decimal are defined inline in ctp_mapping.h
// so hot market-data normalization avoids cross-TU and libm lround() call overhead.

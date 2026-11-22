#pragma once
// A clean clone builds safely with placeholders. Local config.h is never tracked.
#if __has_include("node/include/config.h")
#include "node/include/config.h"
#else
#include "config.example.h"
#endif

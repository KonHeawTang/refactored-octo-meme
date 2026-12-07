#pragma once
// [E5 Security] Real credentials live in the git-ignored config.h; only config.example.h is committed.
#if __has_include("gateway/include/config.h")
#include "gateway/include/config.h"
#else
#include "config.example.h"
#endif

#ifndef VEHICLE_DHT_MODEL
#define VEHICLE_DHT_MODEL DHTesp::DHT11
#endif

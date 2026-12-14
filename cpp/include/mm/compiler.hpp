// Layout hints are confined to exceptional paths; PGO supplies workload-specific probabilities.
#pragma once
#if (defined(__clang__) || defined(__GNUC__)) && !defined(MM_DISABLE_COLD_PATHS)
#define MM_COLD_NOINLINE __attribute__((cold, noinline))
#else
#define MM_COLD_NOINLINE
#endif

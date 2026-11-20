#pragma once

// A memory hierarchy whose page sizes are still the placeholder NONE, as in a header whose pages are not chosen yet.
#define CACHE_SIZE      1000000UL
#define MEMORY_SIZE     100000000UL
#define SSD_SIZE        1000000000UL
#define SSD_PAGE_SIZE   NONE
#define SSD_LATENCY     0.0001
#define SSD_BANDWIDTH   200000000.0
#define HDD_SIZE        0UL
#define HDD_PAGE_SIZE   NONE
#define HDD_LATENCY     0.005
#define HDD_BANDWIDTH   100000000.0

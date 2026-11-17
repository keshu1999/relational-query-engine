#ifndef RQE_MEM_HIERARCHY_H
#define RQE_MEM_HIERARCHY_H

/**
Storage hierarchy:
    sizes in bytes
    latency in seconds
    bandwidth in bytes/second
*/
// These are project parameters, not detected hardware characteristics.

// CPU cache of 1 MB.
// In-memory sorts order runs of this many bytes of rows and then merge them at once.
#define CACHE_SIZE 1000000UL

// Main memory of 100 MB, which caps every project execution budget.
#define MEMORY_SIZE 100000000UL

// SSD: 1 GB.
#define SSD_SIZE 1000000000UL
#define SSD_PAGE_SIZE (256UL * 1024UL)
#define SSD_LATENCY 0.0001
#define SSD_BANDWIDTH 200000000.0

// HDD: a capacity of 0 means unlimited in the project model.
#define HDD_SIZE 0UL
#define HDD_PAGE_SIZE (4UL * 1024UL * 1024UL)
#define HDD_LATENCY 0.005
#define HDD_BANDWIDTH 100000000.0

// Buffer sizes keep modeled latency overhead near 7.1% (SSD) and 10.7% (HDD).
// Merge buffers, rows and metadata must fit within MEMORY_SIZE.
// Automatic tier placement and capacity enforcement are planned.

#endif

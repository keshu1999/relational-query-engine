#ifndef RQE_MEM_HIERARCHY_H
#define RQE_MEM_HIERARCHY_H

// Storage hierarchy: sizes in bytes, latency in seconds, bandwidth in bytes/second.
// These are project parameters, not detected hardware characteristics.

// CPU cache: 1 MB. Cache-sized run formation is not implemented yet.
#define CACHE_SIZE 1000000UL

// Main memory: 100 MB. Project execution budgets cannot exceed this cap.
#define MEMORY_SIZE 100000000UL

// SSD: 1 GB.
#define SSD_SIZE 1000000000UL
#define SSD_PAGE_SIZE 0UL
#define SSD_LATENCY 0.0001
#define SSD_BANDWIDTH 200000000.0

// HDD: a capacity of 0 means unlimited in the project model.
#define HDD_SIZE 0UL
#define HDD_PAGE_SIZE 0UL
#define HDD_LATENCY 0.005
#define HDD_BANDWIDTH 100000000.0

// A PAGE_SIZE of 0 means unset, not a usable transfer size. Before enabling
// device I/O, choose positive sizes using latency, bandwidth, and buffer budgets;
// the device configuration must reject unset sizes. Device I/O is not implemented.

#endif

#ifndef RESOURCE_MONITOR_H
#define RESOURCE_MONITOR_H

struct ResourceStatus {
    float cpuUsage;
    float memoryUsage;
    // Add fields for GPU usage and storage info as needed.
};

ResourceStatus getResourceStatus();

#endif

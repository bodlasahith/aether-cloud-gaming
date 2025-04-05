#ifndef RESOURCE_MONITOR_H
#define RESOURCE_MONITOR_H

struct ResourceStatus {
    float cpuUsage;      // in percentage
    float memoryUsage;   // in percentage
    float gpuUsage;      // in percentage (queried via NVML)
    float storageUsage;  // in percentage used of the main drive
};

ResourceStatus getResourceStatus();

bool getCPUUsage(float &cpuUsage);
bool getMemoryUsage(float &memoryUsage);
bool getStorageUsage(float &storageUsage);
bool getGPUUsage(float &gpuUsage);
ResourceStatus getResourceStatus();

#endif

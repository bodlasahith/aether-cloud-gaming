#include "resource_monitor.h"
#include <iostream>

#ifdef _WIN32
    #include <windows.h>
    // CPU usage via GetSystemTimes.
    static ULARGE_INTEGER lastIdleTime = {0}, lastKernelTime = {0}, lastUserTime = {0};

    bool getCPUUsage(float &cpuUsage) {
        FILETIME idleTime, kernelTime, userTime;
        if (!GetSystemTimes(&idleTime, &kernelTime, &userTime)) {
            return false;
        }
        ULARGE_INTEGER idle, kernel, user;
        idle.LowPart = idleTime.dwLowDateTime; idle.HighPart = idleTime.dwHighDateTime;
        kernel.LowPart = kernelTime.dwLowDateTime; kernel.HighPart = kernelTime.dwHighDateTime;
        user.LowPart = userTime.dwLowDateTime; user.HighPart = userTime.dwHighDateTime;
        ULONGLONG total = kernel.QuadPart + user.QuadPart;
        ULONGLONG totalIdle = idle.QuadPart;
        ULONGLONG diffTotal = total - (lastKernelTime.QuadPart + lastUserTime.QuadPart);
        ULONGLONG diffIdle = totalIdle - lastIdleTime.QuadPart;
        if(diffTotal == 0) {
            cpuUsage = 0.0f;
        } else {
            cpuUsage = (diffTotal - diffIdle) * 100.0f / diffTotal;
        }
        lastIdleTime = idle;
        lastKernelTime = kernel;
        lastUserTime = user;
        return true;
    }

    bool getMemoryUsage(float &memoryUsage) {
        MEMORYSTATUSEX memInfo;
        memInfo.dwLength = sizeof(MEMORYSTATUSEX);
        if (!GlobalMemoryStatusEx(&memInfo))
            return false;
        DWORDLONG total = memInfo.ullTotalPhys;
        DWORDLONG free = memInfo.ullAvailPhys;
        memoryUsage = (1.0f - (free / (float)total)) * 100.0f;
        return true;
    }

    bool getStorageUsage(float &storageUsage) {
        ULARGE_INTEGER freeBytesAvailable, totalNumberOfBytes, totalNumberOfFreeBytes;
        if (!GetDiskFreeSpaceEx("C:\\", &freeBytesAvailable, &totalNumberOfBytes, &totalNumberOfFreeBytes))
            return false;
        storageUsage = (1.0f - (totalNumberOfFreeBytes.QuadPart / (float) totalNumberOfBytes.QuadPart)) * 100.0f;
        return true;
    }
#else
    // Linux implementations
    #include <fstream>
    #include <sstream>
    #include <sys/statvfs.h>
    #include <unistd.h>
    static unsigned long long lastTotalUser = 0, lastTotalUserLow = 0, lastTotalSys = 0, lastTotalIdle = 0;

    bool getCPUUsage(float &cpuUsage) {
        std::ifstream statFile("/proc/stat");
        if (!statFile.is_open())
            return false;
        std::string line;
        std::getline(statFile, line);
        std::istringstream ss(line);
        std::string cpu;
        unsigned long long totalUser, totalUserLow, totalSys, totalIdle;
        ss >> cpu >> totalUser >> totalUserLow >> totalSys >> totalIdle;
        unsigned long long diffUser = totalUser - lastTotalUser;
        unsigned long long diffUserLow = totalUserLow - lastTotalUserLow;
        unsigned long long diffSys = totalSys - lastTotalSys;
        unsigned long long diffIdle = totalIdle - lastTotalIdle;
        unsigned long long diffTotal = diffUser + diffUserLow + diffSys + diffIdle;
        if(diffTotal == 0) {
            cpuUsage = 0.0f;
        } else {
            cpuUsage = (diffTotal - diffIdle) * 100.0f / diffTotal;
        }
        lastTotalUser = totalUser;
        lastTotalUserLow = totalUserLow;
        lastTotalSys = totalSys;
        lastTotalIdle = totalIdle;
        return true;
    }

    bool getMemoryUsage(float &memoryUsage) {
        std::ifstream memFile("/proc/meminfo");
        if (!memFile.is_open())
            return false;
        std::string line;
        unsigned long memTotal = 0, memAvailable = 0;
        while (std::getline(memFile, line)) {
            std::istringstream ss(line);
            std::string key;
            unsigned long value;
            std::string unit;
            ss >> key >> value >> unit;
            if (key == "MemTotal:")
                memTotal = value;
            else if (key == "MemAvailable:") {
                memAvailable = value;
                break;
            }
        }
        if (memTotal == 0)
            return false;
        memoryUsage = (1.0f - (memAvailable / static_cast<float>(memTotal))) * 100.0f;
        return true;
    }

    bool getStorageUsage(float &storageUsage) {
        struct statvfs stat;
        if (statvfs("/", &stat) != 0)
            return false;
        unsigned long total = stat.f_blocks * stat.f_frsize;
        unsigned long free = stat.f_bfree * stat.f_frsize;
        if (total == 0)
            return false;
        storageUsage = (1.0f - (free / static_cast<float>(total))) * 100.0f;
        return true;
    }
#endif

// GPU usage using NVML (works on both Windows and Linux if NVML is installed).
// Built only when CMake finds NVML (AETHER_WITH_NVML); otherwise reports 0%.
#ifndef AETHER_WITH_NVML
bool getGPUUsage(float &gpuUsage) {
    gpuUsage = 0.0f;
    return false;
}
#else
#include <nvml.h>
bool getGPUUsage(float &gpuUsage) {
    static bool nvmlInitialized = false;
    if (!nvmlInitialized) {
        nvmlReturn_t result = nvmlInit();
        if (result != NVML_SUCCESS) {
            std::cerr << "NVML Initialization failed: " << nvmlErrorString(result) << std::endl;
            gpuUsage = 0.0f;
            return false;
        }
        nvmlInitialized = true;
    }
    nvmlDevice_t device;
    nvmlReturn_t result = nvmlDeviceGetHandleByIndex(0, &device);
    if (result != NVML_SUCCESS) {
        std::cerr << "Failed to get NVML handle for GPU 0: " << nvmlErrorString(result) << std::endl;
        gpuUsage = 0.0f;
        return false;
    }
    nvmlUtilization_t utilization;
    result = nvmlDeviceGetUtilizationRates(device, &utilization);
    if (result != NVML_SUCCESS) {
        std::cerr << "Failed to get GPU utilization rates: " << nvmlErrorString(result) << std::endl;
        gpuUsage = 0.0f;
        return false;
    }
    gpuUsage = static_cast<float>(utilization.gpu);
    return true;
}
#endif

ResourceStatus getResourceStatus() {
    ResourceStatus status;
    float cpuUsage = 0.0f, memUsage = 0.0f, storUsage = 0.0f, gpuUsage = 0.0f;
#ifdef _WIN32
    getCPUUsage(cpuUsage);
    getMemoryUsage(memUsage);
    getStorageUsage(storUsage);
#else
    getCPUUsage(cpuUsage);
    getMemoryUsage(memUsage);
    getStorageUsage(storUsage);
#endif
    getGPUUsage(gpuUsage);
    status.cpuUsage = cpuUsage;
    status.memoryUsage = memUsage;
    status.storageUsage = storUsage;
    status.gpuUsage = gpuUsage;
    return status;
}

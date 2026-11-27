// SPDX-License-Identifier: Apache-2.0
#pragma once
#define AV_CAPTURE_MESSAGE L"Henglie.AkashaVeil.Affinity.v1"

// Fixed-width configuration copied into this session's helper DLL before hooks
// are installed. HWND is carried as uint64 for matching-architecture brokers.
struct alignas(8) AvAutoWindowConfig {
    unsigned long size;
    unsigned long owner_pid;
    unsigned long mode;
    unsigned long message;
    unsigned long long owner_created;
    unsigned long long notify_window;
    unsigned long generation;
    unsigned long test_pid;
};

struct AvAutoWindowControl {
    AvAutoWindowConfig config;
    unsigned long thread_id;
    volatile long error;
};

#pragma once

// only the diagnostic build shares a rolling timing history with scripts/pacing.py
#ifdef QB_PACING
#include <windows.h>
#include <cstdio>
#include <cstring>

namespace pacing {

inline double Now() {
    LARGE_INTEGER counter, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return double(counter.QuadPart) / double(frequency.QuadPart);
}

struct Event {
    LONG64 sequence;
    char name[16];
    double time, a, b, c, d, e;
};
struct History {
    LONG64 next;
    Event events[131072];
};
static_assert(sizeof(Event) == 72);

struct Mapping {
    HANDLE file = nullptr;
    History* history = nullptr;
    Mapping() {
        wchar_t name[64];
        swprintf_s(name, L"Local\\QuestPacing1-%lu", GetCurrentProcessId());
        file = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(History), name);
        if (file) history = (History*)MapViewOfFile(file, FILE_MAP_WRITE, 0, 0, sizeof(History));
    }
    ~Mapping() {
        if (history) UnmapViewOfFile(history);
        if (file) CloseHandle(file);
    }
};

inline void Record(const char* name, double a = 0, double b = 0, double c = 0, double d = 0, double e = 0) {
    static Mapping mapping;
    History* h = mapping.history;
    if (!h) return;
    // both dlls reserve slots independently. publish only after the whole record is ready.
    const LONG64 n = InterlockedIncrement64(&h->next);
    Event& event = h->events[(n - 1) & 131071];
    InterlockedExchange64(&event.sequence, 0);
    strcpy_s(event.name, name);
    event.time = Now();
    event.a = a;
    event.b = b;
    event.c = c;
    event.d = d;
    event.e = e;
    InterlockedExchange64(&event.sequence, n);
}

}  // namespace pacing
#define QB_TRACE(...) pacing::Record(__VA_ARGS__)
#define QB_START(name) const double name = pacing::Now()
#else
#define QB_TRACE(...) ((void)0)
#define QB_START(name) ((void)0)
#endif

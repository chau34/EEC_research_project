/* Process
 *
 * Contains processes' arrival time, remaining time, completion time, and PID
 * Work needed to be done by processes are effectively remaining time slices
 *
 * Created on 10/25/2026 for research purposes
 */

#pragma once
#include <vector>
#include <memory>
#include <cstdint>

#define CREDIT_MAX (TIME_QUANTUM)
#define CREDIT_GAIN (TIME_QUANTUM / 20)
#define MIN_REM_YIELD (TIME_QUANTUM / 2)
#define VIOLATION_MAX 3

/* IO items for when processes will need to block for IO */
struct IO {
    std::uint64_t start_time;
    std::uint64_t duration;
};

struct Process {
    std::vector<IO> io;
    std::uint64_t arrival;
    std::uint64_t completion;
    std::uint64_t last_run;
    signed int last_core;
    int finished;
    int remaining;
    int PID;
    // keeps track of cache usage
    int cache_hot_duration;             // time cache stays hot due to last I/O
    std::uint64_t cache_hot_until;      // how long cache remains hot when context switched in
    bool context_switched_hot;
    bool context_switched_from_io;
    // used for hybrid scheduler credit/honesty points
    int quantum_credit;
    std::uint64_t yield_time;           // for stale voluntary yields
    double honesty;                     // 0 = honest, [-1, 1] range, >0 is lying about longer run, <0 is lying about shorter run
    int declared;
    int current_slice;
    int violations;                     // violation of declared runtime
    // use by improved preemptive
    bool ignore_preempt;
    // Set by workload generator
    int type_id;
    int work;
    int io_count;
    std::uint64_t io_total; // Total time spent blocked on I/O
};

extern std::vector<std::shared_ptr<Process>> process_list;

extern std::uint64_t context_switches;

std::shared_ptr<Process> getProcess(int pid);

// used for hybrid scheduler
int declaredRunTime(int pid);
void futureYield(int pid);
void timeSlice(std::shared_ptr<Process> p);

void blockIO(int pid);
void contextSwitchIn(int core, int pid);
void contextSwitchOut(int core);
void contextSwitchFinish(int pid);

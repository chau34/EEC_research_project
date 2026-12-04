#include "process.h"
#include "event.h"
#include "scheduler.h"
#include "core.h"
#include "energy_params.h"
#include <algorithm>

#define CACHE_HOT_MAX (TIME_QUANTUM)
#define CACHE_HOT_RATIO 0.5

// time for a process to populate L2 cache
#define CACHE_SATURATE_US (1 * TICK_US)

std::vector<std::shared_ptr<Process>> process_list;
std::uint64_t context_switches = 0;

/* what processes declare as their remaining runtime
 * processes will try to yield if honest */
int runTimeLeft(std::shared_ptr<Process> p) {
    int actual = p->io.empty() ? p->remaining
        : p->io.front().start_time - p->finished;
    return actual * (1.0 + p->honesty);
}

/* get the time slice for how long process can run */
void timeSlice(std::shared_ptr<Process> p) {
    int declared = runTimeLeft(p);
    p->declared = declared;
    // behave like preemptive if too much violations
    int slice = p->violations >= VIOLATION_MAX ? TIME_QUANTUM
        : std::clamp(declared, QUANTUM_MIN, (int) QUANTUM_MAX);
    p->current_slice = slice;
    event_queue.push({EventType::TimeSliceEnd, slice + real_time, p->PID});
}

/* Used when IO event occurs */
void blockIO(int pid) {
    std::shared_ptr<Process> p = getProcess(pid);
    // stale IO event
    if (p->last_core < 0 || cores[p->last_core]->running != p
    || cores[p->last_core]->context_switching || cores[p->last_core]->timer_interrupted)
        return;
    calculateTimeSpent(p);
    // if hybrid, add quantum credit for yielding early
    if (sched_mode == SchedulerMode::Hybrid) {
        int rem = getRemainingQuantum(pid);
        p->quantum_credit = std::min((int) CREDIT_MAX, p->quantum_credit + rem);
    }
    Event e2 = {EventType::IOEnd, real_time + p->io.front().duration, pid};
    event_queue.push(e2);
    // add duration of cache hot after I/O
    // TODO: take into account cache decay if page coloring is not implemented
    p->cache_hot_duration = CACHE_HOT_RATIO * p->io.front().duration;
    // cap max for duration because cache has max capacity too
    if (p->cache_hot_duration > CACHE_HOT_MAX)
        p->cache_hot_duration = CACHE_HOT_MAX;
    p->context_switched_from_io = true;
    // caps the cache hot duration to the next I/O
    p->cache_hot_until = 0;
    p->context_switched_hot = false;
    p->io.erase(p->io.begin());
    contextSwitchOut(p->last_core);
    schedule();
}

/* Used for hybrid mode for processes to get quantum credit */
void futureYield(std::shared_ptr<Process> process) {
    // check if future yield already exists or nothing to yield for
    if (process->yield_time > real_time || ready_queue.empty())
        return;
    // if no IO or no IO in current quantum, try to yield early
    std::uint64_t rem =  getRemainingQuantum(process->PID);
    int gain = std::min(CREDIT_GAIN, rem);
    if ((process->io.empty() || 
    process->io.front().start_time > process->finished + rem)
    && rem >= MIN_REM_YIELD && process->quantum_credit < CREDIT_MAX - gain
    && process->remaining > rem) {
        int duration = rem - gain;
        // return if cache is hot at early yield time
        if (process->cache_hot_until > real_time + duration)
            return;
        addYieldEvent(process->PID, duration);
    }
}

/* Flush the cache at C3 */
void C3CacheFlush(std::shared_ptr<Core> core) {
    std::uint64_t idle = real_time - core->last_idle;
    if (idle >= C3_TARGET_RESIDENCY_US) {
        std::uint64_t new_flush = core->last_idle + C3_TARGET_RESIDENCY_US;
        if (core->last_cache_flush < new_flush)
            core->last_cache_flush = new_flush;
    }
}

std::uint64_t stateWakeLatency(std::shared_ptr<Core> core) {
    std::uint64_t idle = real_time - core->last_idle;
    if (idle >= C6_TARGET_RESIDENCY_US)
        return C6_EXIT_US;
    else if (idle >= C3_TARGET_RESIDENCY_US)
        return C3_EXIT_US;
    else if (idle >= C1_TARGET_RESIDENCY_US)
        return C1_EXIT_US;
    return 0;
}

std::uint64_t cacheLatency(std::shared_ptr<Core> core, std::shared_ptr<Process> process) {
    // scale cache refill cost by how long the process has been running
    double warm_factor = std::min(1.0, (double) process->finished / CACHE_SATURATE_US);
    if (warm_factor <= 0.0)
        return 0;

    if (core->last_cache_flush >= process->last_run) {
        process->context_switched_hot = false;
        return REFILL_POSTFLUSH_US * warm_factor;
    }

    if (process->last_core != core->core_num || core->last_pid != process->PID) {
        if (process->context_switched_hot) {
            process->context_switched_hot = false;
            return REFILL_POSTFLUSH_US * warm_factor;
        }
        return REFILL_MIGRATE_US * warm_factor;
    }
    return 0;
}

void contextSwitchIn(int core_id, int pid) {
    std::shared_ptr<Core> core = cores[core_id];
    C3CacheFlush(core);
    std::shared_ptr<Process> process = getProcess(pid);
    core->context_switching = true;
    core->running = process;
    context_switches++;
    process->ignore_preempt = false;
    event_queue.push({EventType::ContextSwitchEnd, 
        real_time + stateWakeLatency(core) + CONTEXT_SWITCH_US + cacheLatency(core, process), pid});
}

void contextSwitchFinish(int pid) {
    std::shared_ptr<Process> process = getProcess(pid);

    // find the core that was context switching in this process
    for (int i = 0; i < NUM_CORES; i++) {
        std::shared_ptr<Core> core = cores[i];
        if (core->running && core->running->PID == pid && core->context_switching) {
            core->context_switching = false;
            core->running->last_core = core->core_num;
            core->running->last_run = real_time;
            core->last_pid = pid;

            // set up cache hotness if comes from IO
            // TODO: cache decay or cache eviction smth
            if (process->context_switched_from_io) {
                process->cache_hot_until = real_time + process->cache_hot_duration;
                process->context_switched_from_io = false;
            }

            // if hybrid, set time slice
            if (sched_mode == SchedulerMode::Hybrid)
                timeSlice(process);

            // generate IO event if there is one within time quantum
            addIOEvent(pid);
            // generate exit event if current process will finish before time quantum
            addExitEvent(core->core_num, pid);

            // if hybrid and honest, try to yield early to get quantum credit
            if (sched_mode == SchedulerMode::Hybrid && process->honesty >= 0)
                futureYield(process);

            return;
        }
    } 
}

void contextSwitchOut(int core_id) {
    std::shared_ptr<Core> core = cores[core_id];
    // cache was hot, will cause extra latency when context switch in
    if (real_time < core->running->cache_hot_until) {
        core->running->context_switched_hot = true;
        core->running->cache_hot_until = 0;
    }
    // remove stale yields, if any
    core->running->yield_time = 0;
        
    core->running = NULL;
    // this is safety net for failed context switch
    core->context_switching = false;
    core->last_idle = real_time;
}


std::shared_ptr<Process> getProcess(int pid) {
    return process_list.at(pid);
}

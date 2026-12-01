#include "scheduler.h"
#include "process.h"
#include "core.h"
#include <iostream>
#include <algorithm>
#include <climits>

// used for preemptive delay in improved preemptive mode
#define DELAY_MAX (TIME_QUANTUM / 10)

std::queue<int> ready_queue;

/* Determine whether process wants to "borrow" time quantum
 * If yes, determine if it has enough credit */
void quantumBank(std::shared_ptr<Process> process, int core) {
    // check if future yield already scheduled, meaning this process just got to run
    if (process->yield_time > real_time)
        return;
    signed int borrowing = process->cache_hot_until - real_time;
    // if process is not honest, it will want to extend as much as possible
    if (process->honesty != 0)
        borrowing = std::min({process->quantum_credit, EXTENSION_MAX, process->remaining});
    else
        borrowing = std::min({borrowing, EXTENSION_MAX, process->remaining});
    if (borrowing > 0 && process->quantum_credit >= borrowing) {
        process->quantum_credit -= borrowing;
        // add dummy time slice for the extension
        process->current_slice = borrowing;
        process->declared = INT_MAX;
        event_queue.push({EventType::TimeSliceEnd, real_time + borrowing, process->PID});
        addIOEvent(process->PID);
        addExitEvent(core, process->PID);
        return;
    }
    int pid = ready_queue.front();
    ready_queue.pop();
    ready_queue.push(process->PID);
    contextSwitchOut(core);
    contextSwitchIn(core, pid);
}

/* This should never be called in a cooperative scheduler */
void timerInterrupt() {
    switch (sched_mode) {
        // this should never happen, but just in case
        case SchedulerMode::Cooperative:
        case SchedulerMode::Hybrid:
            return;
        case SchedulerMode::Preemptive: {
            for (int i = 0; i < NUM_CORES && !ready_queue.empty(); i++) {
                if (cores[i]->running && !cores[i]->context_switching 
                && cores[i]->running->last_run != real_time) {
                    int pid = ready_queue.front();
                    ready_queue.pop();
                    ready_queue.push(cores[i]->running->PID);
                    contextSwitchOut(i);
                    contextSwitchIn(i, pid);
                }
            }
            break;
        }
        case SchedulerMode::Improved_Preemptive: {
            for (int i = 0; i < NUM_CORES && !ready_queue.empty(); i++) {
                std::shared_ptr<Process> p = cores[i]->running;
                if (p && !cores[i]->context_switching 
                && p->last_run != real_time) {
                    // check if process finishes soon, let it finish
                    if (p->remaining <= DELAY_MAX)
                        continue;
                    // check if process gets IO soon, let it finish
                    if (!p->io.empty() && p->io.front().start_time >= p->finished) {
                        uint64_t until_io = p->io.front().start_time - p->finished;
                        if (until_io <= DELAY_MAX) {
                            continue;
                        }
                    }
                    // check if delaying for cache hotness, give full quantum
                    if (!p->ignore_preempt && ready_queue.size() <= NUM_CORES 
                    && p->cache_hot_until > real_time
                    && p->cache_hot_until - real_time <= TIME_QUANTUM
                    && p->yield_time <= real_time) {
                        p->ignore_preempt = true;
                        continue;
                    }
                    int pid = ready_queue.front();
                    ready_queue.pop();
                    ready_queue.push(cores[i]->running->PID);
                    contextSwitchOut(i);
                    contextSwitchIn(i, pid);
                }
            }
            break;
        }
        // // old code for hybrid scheduler
        //  {
        //     for (int i = 0; i < NUM_CORES && !ready_queue.empty(); i++) {
        //         // makes sure process has ran for at least half a quantum to be considered to switch
        //         if (cores[i]->running && !cores[i]->context_switching 
        //         && cores[i]->running->last_run < real_time - MIN_REM_YIELD) {
        //             quantumBank(cores[i]->running, i);
        //         }
        //     }
        //     break;
        // }
    }
    schedule();
}

/* Try to put waiting tasks into idle cores, if any */
void schedule() {
    for (int i = 0; i < NUM_CORES && !ready_queue.empty(); i++) {
        if (!cores[i]->running) {
            int pid = ready_queue.front();
            ready_queue.pop();
            contextSwitchIn(i, pid);
        }
    }
}

/* Puts process in ready queue of scheduler */
void processArrives(int pid) {
    ready_queue.push(pid);
    schedule();
}

/* Removes process forever, should be the process currently running */
bool processExits(int pid) {
    bool found = false;
    for (int core = 0; core < NUM_CORES; core++) {
        std::shared_ptr<Process> p = cores[core]->running;
        if (p && p->PID == pid) {
            p->completion = real_time;
            contextSwitchOut(core);
            found = true;
            break;
        }
    }
    if (found)
        schedule();
    return found;
}


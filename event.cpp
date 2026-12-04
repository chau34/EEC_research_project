#include "event.h"
#include "scheduler.h"
#include "process.h"
#include "core.h"
#include "workload.h"
#include <stdio.h>
#include <climits>
#include "energy_params.h"

std::size_t finished_proc = 0;

std::uint64_t last_energy_time = 0;
std::uint64_t total_energy_nj = 0;

SchedulerMode sched_mode;

std::uint64_t real_time = 0;
std::priority_queue<Event, std::vector<Event>, Compare> event_queue;

/* Start the first timer event and run */
void startSimulation(SchedulerMode mode) {
    sched_mode = mode;
    initCores();
    // ignore timer interrupts for cooperative mode
    if (mode == SchedulerMode::Preemptive || mode == SchedulerMode::Improved_Preemptive) {
        Event e = {EventType::Timer, real_time = TIME_QUANTUM};
        event_queue.push(e);
    }

    // Avoid infinite loop
    if (process_list.empty()) {
        fprintf(stderr, "error: workload generated no processes\n");
        exit(2);
    }
    eventLoop();

    fprintf(stderr, "error: simulation ended with %zu of %zu processes finished\n",
            finished_proc, process_list.size());
    printReport(false);
    exit(1);
}

void endSimulation() {
    printReport(true);
    printf("Finish!\n");
    exit(0);
}

std::uint64_t getRemainingQuantum(int pid) {
    std::shared_ptr<Process> p = getProcess(pid);
    switch (sched_mode) {
        case SchedulerMode::Cooperative:
            return UINT_MAX;
        case SchedulerMode::Hybrid: {
            int ran = real_time - p->last_run;
            return ran < p->current_slice ? p->current_slice - ran : 0;
        }
        default:
            return TIME_QUANTUM - (real_time % TIME_QUANTUM);
    }
}

void addYieldEvent(int pid, int duration) {
    std::shared_ptr<Process> p = getProcess(pid);
    p->yield_time = real_time + duration;
    Event e = {EventType::ProcessYield, 
        real_time + duration, pid};
    event_queue.push(e);
}

/* Calculate whether process exit event should be added
 * Only push if less than time quantum, should never have exit events
 * between quantums/other events */
void addExitEvent(int core, int pid) {
    std::uint64_t rem = getRemainingQuantum(pid);
    if (cores[core]->running->remaining <= rem) {
        Event e = {EventType::ProcessExit, 
            real_time + cores[core]->running->remaining, pid};
        event_queue.push(e);
    }
}

/* Calculate whether proccess IO start and end event 
 * should be added */
void addIOEvent(int pid) {
    std::shared_ptr<Process> p = getProcess(pid);
    if (!p->io.empty() && p->finished <= p->io.front().start_time) {
        // for hybrid, it's ok for IO event to be at same time as end of slice
        if ((sched_mode == SchedulerMode::Hybrid
        && p->finished + getRemainingQuantum(pid) >= p->io.front().start_time)
        || p->finished + getRemainingQuantum(pid) > p->io.front().start_time){
            int io_start = p->io.front().start_time - p->finished;
            Event e1 = {EventType::IOStart, real_time + io_start, pid};
            event_queue.push(e1);
        }
    }
}

void calculateTimeSpent(std::shared_ptr<Process> p) {
    // calculate time spent
    if (p) {
        int runtime = real_time - p->last_run;
        p->remaining -= runtime;
        p->finished += runtime;
    }
}

bool staleExitEvent(int pid, std::uint64_t time) {
    std::shared_ptr<Process> p = getProcess(pid);
    int core = p->last_core;
    return !p || cores[core]->running != p || cores[core]->context_switching
        || p->last_run + p->remaining != time;
}

bool staleYieldEvent(std::shared_ptr<Process> p, std::uint64_t time) {
    int core = p->last_core;
    return !p || core < 0 || cores[core]->running != p
        || cores[core]->context_switching || p->yield_time != time;
}

bool staleTimeSliceEvent(std::shared_ptr<Process> p, std::uint64_t time) {
    int core = p->last_core;
    return !p || core < 0 || cores[core]->running != p
        || cores[core]->context_switching || p->last_run + p->current_slice != time;
}

void timerInterruptFinish() {
    // check all cores to add exit events
    std::shared_ptr<Process> prev[NUM_CORES];
    for (int i = 0; i < NUM_CORES; i++) {
        prev[i] = cores[i]->running;
    }
    timerInterrupt();
    // only add exit/IO event if running same process as before
    for (int i = 0; i < NUM_CORES; i++) {
        cores[i]->timer_interrupted = false;
        if (prev[i] && (prev[i] == cores[i]->running) && !cores[i]->context_switching) {
            cores[i]->running->last_run = real_time;
            addIOEvent(cores[i]->running->PID);
            addExitEvent(i, cores[i]->running->PID);
        }
    }
}

void Event::runEvent() {
    switch (this->type) {
        case EventType::Timer: {
            for (int i = 0; i < NUM_CORES; i++) {
                if (cores[i]->running && !cores[i]->context_switching) {
                    calculateTimeSpent(cores[i]->running);
                    cores[i]->timer_interrupted = true;
                }
            }
            // push timer interrupt latency event and next timer interrupt
            event_queue.push({EventType::TimerEnd, real_time + TIMER_INTERRUPT_US});
            event_queue.push({EventType::Timer, real_time + TIME_QUANTUM});
            break;
        }
        case EventType::ProcessArrival: {
            processArrives(this->pid);
            break;
        }
        case EventType::ProcessExit: {
            if (!staleExitEvent(this->pid, this->time) && processExits(this->pid)) {
                finished_proc++;
                if (finished_proc == process_list.size())
                    endSimulation();
            }
            break;
        }
        case EventType::IOStart: {
            blockIO(this->pid);
            break;
        }
        case EventType::IOEnd: {
            processArrives(this->pid);
            break;
        }
        case EventType::ContextSwitchEnd: {
            contextSwitchFinish(this->pid);
            break;
        }
        case EventType::TimerEnd: {
            timerInterruptFinish();
            break;
        }
        case EventType::ProcessYield: {
            // ignore yield if ready queue empty
            if (ready_queue.empty())
                break;
            std::shared_ptr<Process> p = getProcess(this->pid);
            int core = p->last_core;
            if (staleYieldEvent(p, this->time))
                break;
            p->quantum_credit = std::min((int) CREDIT_MAX, p->quantum_credit + (int)getRemainingQuantum(this->pid));
            // if timer at same time, timer will calculate time spent
            if (!cores[core]->timer_interrupted)
                calculateTimeSpent(p);
            contextSwitchOut(core);
            ready_queue.push(pid);
            schedule();
            break;
        }
        case EventType::TimeSliceEnd: {
            // check if process has kept promise and yielded from this core
            std::shared_ptr<Process> p = getProcess(this->pid);
            if (staleTimeSliceEvent(p, this->time))
                break;
            int core = p->last_core;
            calculateTimeSpent(p);
            p->last_run = real_time;

            if (p->declared <= p->current_slice)
                p->violations++;
            // remove all credit if violated multiple times
            if (p->violations >= VIOLATION_MAX)
                p->quantum_credit = 0;
            
            // if ready queue empty, give me more time slice
            if (ready_queue.empty()) {
                timeSlice(p);
                addIOEvent(p->PID);
                addExitEvent(core, p->PID);
            } else
                quantumBank(p, p->last_core);
            // schedule other cores if idle
            schedule();
            break;
        }
    }   
}

std::uint64_t time_idle(std::uint64_t current_time, std::uint64_t start_of_idle, std::uint64_t end_of_idle) {
    std::uint64_t start = std::max(last_energy_time, start_of_idle);
    std::uint64_t end = std::min(current_time, end_of_idle);
    return end > start ? end - start : 0;
}

void add_energy(uint64_t current_time) {
    // count numbers of active cores
    int active = 0;
    // keep track of energy saved from idle mode
    std::uint64_t saved_nj = 0;
    for (int i = 0; i < NUM_CORES; i++) {
        if (cores[i]->running) {
            active++;
            continue;
        }

        // idle core: split [last_energy_time, current_time) by depth
        std::uint64_t last_idle = cores[i]->last_idle;
        std::uint64_t c3_start = last_idle + C3_TARGET_RESIDENCY_US;
        std::uint64_t c6_start = last_idle + C6_TARGET_RESIDENCY_US;
        std::uint64_t time_in_c3 = time_idle(current_time, c3_start, c6_start);
        std::uint64_t time_in_c6 = time_idle(current_time, c6_start, UINT64_MAX);

        saved_nj += time_in_c3 * (C1_IDLE_POWER_MW - C3_IDLE_POWER_MW);
        saved_nj += time_in_c6 * (C1_IDLE_POWER_MW - C6_IDLE_POWER_MW);
    }

    // power model from energy_params.h
    std::uint64_t mw = (active == 0) ? SHARED_IDLE_MW : SHARED_ACTIVE_MW + active * P_ACTIVE_MW;

    total_energy_nj += mw * (current_time - last_energy_time) - saved_nj;
    last_energy_time = current_time;
}

/* Event loop that runs timer events and process arrivals/exits
 * Jumps from one event time to the next for speed
 */
void eventLoop() {
    while(!event_queue.empty()) {
        Event next = event_queue.top();
        real_time = next.time;
        add_energy(real_time);
        event_queue.pop();
        next.runEvent();    
    }
}

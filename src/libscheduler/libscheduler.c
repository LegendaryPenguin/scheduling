/** @file libscheduler.c
 */

#include "libscheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../libpriqueue/libpriqueue.h"

/**
  Stores information making up a job to be scheduled including any statistics.

  You may need to define some global variables or a struct to store your job
  queue elements.
*/
typedef struct _job_t {
  int job_number;
  int arrival_time;   // when the job originally showed up, mainly for tie breaks
  int running_time;   // full burst time from the input
  int remaining_time; // how much time is still left for this job
  int priority;
  int first_run_time;  // first actual CPU time for response time, stays -1 until then
  int core_start_time; // when this job was most recently placed onto a core
  int finish_time;
  int core_id; // which core it is on right now, -1 means waiting in queue
  int rr_seq;  // used to preserve RR ordering when jobs get re-added
} job_t;

/* ---------- scheduler globals ---------- */

static scheme_t g_scheme;
static int g_num_cores;
static job_t **g_cores; /* g_cores[i] holds the job on core i, NULL means idle */
static priqueue_t g_queue;
static int g_rr_seq; /* always increasing counter for RR ordering */

// running totals for final averages
static int g_num_jobs;
static float g_total_waiting_time;
static float g_total_turnaround_time;
static float g_total_response_time;

/* ---------- comparers ---------- */

static int cmp_fcfs(const void *a, const void *b) {
  const job_t *ja = (const job_t *)a;
  const job_t *jb = (const job_t *)b;
  return ja->arrival_time - jb->arrival_time;
}

static int cmp_sjf(const void *a, const void *b) {
  const job_t *ja = (const job_t *)a;
  const job_t *jb = (const job_t *)b;
  if (ja->remaining_time != jb->remaining_time)
    return ja->remaining_time - jb->remaining_time;
  return ja->arrival_time - jb->arrival_time;
}

static int cmp_pri(const void *a, const void *b) {
  const job_t *ja = (const job_t *)a;
  const job_t *jb = (const job_t *)b;
  if (ja->priority != jb->priority) return ja->priority - jb->priority;
  return ja->arrival_time - jb->arrival_time;
}

// RR does not care about priority or burst length, just queue order
static int cmp_rr(const void *a, const void *b) {
  const job_t *ja = (const job_t *)a;
  const job_t *jb = (const job_t *)b;
  return ja->rr_seq - jb->rr_seq;
}

static int (*get_comparer(void))(const void *, const void *) {
  switch (g_scheme) {
    case FCFS:
      return cmp_fcfs;
    case SJF:
    case PSJF:
      return cmp_sjf;
    case PRI:
    case PPRI:
      return cmp_pri;
    case RR:
      return cmp_rr;
    default:
      return cmp_fcfs;
  }
}

/* ----- Helper Functions ----- */

// grab the first open core with the smallest id
static int find_idle_core(void) {
  for (int i = 0; i < g_num_cores; i++)
    if (g_cores[i] == NULL) return i;
  return -1;
}

// for PSJF/PPRI, find which running job is the "worst" one that the new job can replace
static int find_preempt_core(job_t *challenger) {
  int worst_core = -1;
  job_t *worst_job_real = NULL;
  job_t worst_shadow;
  int (*cmp)(const void *, const void *) = get_comparer();

  for (int i = 0; i < g_num_cores; i++) {
    job_t *running = g_cores[i];
    if (running == NULL) continue;

    // shadow copy so we can compare using up-to-date remaining time
    job_t shadow = *running;
    shadow.remaining_time = running->remaining_time - (challenger->arrival_time - running->core_start_time);

    if (worst_job_real == NULL || cmp(&shadow, &worst_shadow) > 0) {
      worst_shadow = shadow;
      worst_job_real = running;
      worst_core = i;
    }
  }

  // only preempt if the arriving job is actually better than that running job
  if (worst_job_real != NULL && cmp(challenger, &worst_shadow) < 0) { return worst_core; }

  return -1;
}

// put a job onto a specific core and record when that placement happened
static void place_on_core(job_t *job, int core_id, int time) {
  job->core_id = core_id;
  job->core_start_time = time;
  if (job->first_run_time == -1) job->first_run_time = time;
  g_cores[core_id] = job;
}

/*
 * Kicks the current job off a core at the given time.
 * Recomputes remaining time, clears its core info, and tosses it back in the queue.
 * If it got placed and removed in the exact same time unit, undo first_run_time
 * since it never actually got a CPU cycle.
 */
static void preempt_core(int core_id, int time) {
  job_t *victim = g_cores[core_id];
  if (victim == NULL) return;

  int ran = time - victim->core_start_time;
  victim->remaining_time -= ran;

  // scheduled but never really executed
  if (ran == 0 && victim->first_run_time == time) victim->first_run_time = -1;

  victim->core_id = -1;
  victim->core_start_time = -1;
  g_cores[core_id] = NULL;

  priqueue_offer(&g_queue, victim);
}

/**
  Initalizes the scheduler.

  Assumptions:
    - You may assume this will be the first scheduler function called.
    - You may assume this function will be called once once.
    - You may assume that cores is a positive, non-zero number.
    - You may assume that scheme is a valid scheduling scheme.

  @param cores the number of cores that is available by the scheduler. These
  cores will be known as core(id=0), core(id=1), ..., core(id=cores-1).
  @param scheme  the scheduling scheme that should be used. This value will be
  one of the six enum values of scheme_t
*/
void scheduler_start_up(int cores, scheme_t scheme) {
  g_scheme = scheme;
  g_num_cores = cores;
  g_rr_seq = 0;
  g_num_jobs = 0;
  g_total_waiting_time = 0.0f;
  g_total_turnaround_time = 0.0f;
  g_total_response_time = 0.0f;

  g_cores = calloc(cores, sizeof(job_t *));
  priqueue_init(&g_queue, get_comparer());
}

/**
  Called when a new job arrives.

  If multiple cores are idle, the job should be assigned to the core with the
  lowest id.
  If the job arriving should be scheduled to run during the next
  time cycle, return the zero-based index of the core the job should be
  scheduled on. If another job is already running on the core specified,
  this will preempt the currently running job.
  Assumption:
    - You may assume that every job wil have a unique arrival time.

  @param job_number a globally unique identification number of the job arriving.
  @param time the current time of the simulator.
  @param running_time the total number of time units this job will run before it
  will be finished.
  @param priority the priority of the job. (The lower the value, the higher the
  priority.)
  @return index of core job should be scheduled on
  @return -1 if no scheduling changes should be made.

 */
int scheduler_new_job(int job_number, int time, int running_time, int priority) {
  job_t *job = malloc(sizeof(job_t));
  job->job_number = job_number;
  job->arrival_time = time;
  job->running_time = running_time;
  job->remaining_time = running_time;
  job->priority = priority;
  job->first_run_time = -1;
  job->core_start_time = -1;
  job->finish_time = -1;
  job->core_id = -1;
  job->rr_seq = g_rr_seq++;

  g_num_jobs++;

  // easiest case: just place it on an idle core
  int idle = find_idle_core();
  if (idle != -1) {
    place_on_core(job, idle, time);
    return idle;
  }

  // for preemptive schemes, see if this new job deserves to bump someone off
  if (g_scheme == PSJF || g_scheme == PPRI) {
    int victim_core = find_preempt_core(job);
    if (victim_core != -1) {
      preempt_core(victim_core, time);
      place_on_core(job, victim_core, time);
      return victim_core;
    }
  }

  // otherwise it just waits in the queue
  priqueue_offer(&g_queue, job);
  return -1;
}

/**
  Called when a job has completed execution.

  The core_id, job_number and time parameters are provided for convenience. You
  may be able to calculate the values with your own data structure. If any job
  should be scheduled to run on the core free'd up by the finished job, return
  the job_number of the job that should be scheduled to run on core core_id.

  @param core_id the zero-based index of the core where the job was located.
  @param job_number a globally unique identification number of the job.
  @param time the current time of the simulator.
  @return job_number of the job that should be scheduled to run on core core_id
  @return -1 if core should remain idle.
 */
int scheduler_job_finished(int core_id, int job_number, int time) {
  job_t *finished = g_cores[core_id];
  g_cores[core_id] = NULL;

  finished->finish_time = time;

  int turnaround = finished->finish_time - finished->arrival_time;
  int response = finished->first_run_time - finished->arrival_time;
  int waiting = turnaround - finished->running_time;

  g_total_turnaround_time += (float)turnaround;
  g_total_response_time += (float)response;
  g_total_waiting_time += (float)waiting;

  free(finished);

  // pull the next waiting job, if there is one
  job_t *next = (job_t *)priqueue_poll(&g_queue);
  if (next == NULL) return -1;

  place_on_core(next, core_id, time);
  return next->job_number;
}

/**
  When the scheme is set to RR, called when the quantum timer has expired
  on a core.

  If any job should be scheduled to run on the core free'd up by
  the quantum expiration, return the job_number of the job that should be
  scheduled to run on core core_id.

  @param core_id the zero-based index of the core where the quantum has expired.
  @param time the current time of the simulator.
  @return job_number of the job that should be scheduled on core cord_id
  @return -1 if core should remain idle
 */
int scheduler_quantum_expired(int core_id, int time) {
  job_t *current = g_cores[core_id];

  // subtract off the amount of time it just used in this slice
  current->remaining_time -= (time - current->core_start_time);

  // move it out of the core and tag it with a new RR position
  current->rr_seq = g_rr_seq++;
  current->core_id = -1;
  current->core_start_time = -1;
  g_cores[core_id] = NULL;

  // if nobody else is waiting, let the same job keep going
  if (priqueue_size(&g_queue) == 0) {
    place_on_core(current, core_id, time);
    return current->job_number;
  }

  priqueue_offer(&g_queue, current);

  job_t *next = (job_t *)priqueue_poll(&g_queue);
  place_on_core(next, core_id, time);
  return next->job_number;
}

/**
  Returns the average waiting time of all jobs scheduled by your scheduler.

  Assumptions:
    - This function will only be called after all scheduling is complete (all
  jobs that have arrived will have finished and no new jobs will arrive).
  @return the average waiting time of all jobs scheduled.
 */
float scheduler_average_waiting_time() {
  if (g_num_jobs == 0) return 0.0f;
  return g_total_waiting_time / (float)g_num_jobs;
}

/**
  Returns the average turnaround time of all jobs scheduled by your scheduler.

  Assumptions:
    - This function will only be called after all scheduling is complete (all
  jobs that have arrived will have finished and no new jobs will arrive).
  @return the average turnaround time of all jobs scheduled.
 */
float scheduler_average_turnaround_time() {
  if (g_num_jobs == 0) return 0.0f;
  return g_total_turnaround_time / (float)g_num_jobs;
}

/**
  Returns the average response time of all jobs scheduled by your scheduler.

  Assumptions:
    - This function will only be called after all scheduling is complete (all
  jobs that have arrived will have finished and no new jobs will arrive).
  @return the average response time of all jobs scheduled.
 */
float scheduler_average_response_time() {
  if (g_num_jobs == 0) return 0.0f;
  return g_total_response_time / (float)g_num_jobs;
}

/**
  Free any memory associated with your scheduler.

  Assumption:
    - This function will be the last function called in your library.
*/
void scheduler_clean_up() {

  // free anything still sitting on a core
  for (int i = 0; i < g_num_cores; i++) {
    if (g_cores[i] != NULL) {
      free(g_cores[i]);
      g_cores[i] = NULL;
    }
  }
  free(g_cores);
  g_cores = NULL;

  // free anything still left waiting in the queue
  job_t *job;
  while ((job = (job_t *)priqueue_poll(&g_queue)) != NULL) free(job);

  priqueue_destroy(&g_queue);
}

/**
  This function may print out any debugging information you choose. This
  function will be called by the simulator after every call the simulator
  makes to your scheduler.
  In our provided output, we have implemented this function to list the jobs in
  the order they are to be scheduled. Furthermore, we have also listed the
  current state of the job (either running on a given core or idle). For
  example, if we have a non-preemptive algorithm and job(id=4) has began
  running, job(id=2) arrives with a higher priority, and job(id=1) arrives with
  a lower priority, the output in our sample output will be:

    2(-1) 4(0) 1(-1)

  This function is not required and will not be graded. You may leave it
  blank if you do not find it useful.
 */
void scheduler_show_queue() {}
#include "jobs/jobs.h"

#include <SDL3/SDL.h>

#include "debug.h"

#define MAX_WORKERS 63

typedef struct
{
    JobFunction function;
    void* context;
    int count;
    int batch;
    SDL_AtomicInt next; // the first item nobody took
} Job;

static SDL_Mutex* mutex;          // protects everything down to `quit`
static SDL_Condition* work_ready;
static SDL_Condition* work_done;
static Job* current;              // NULL : nothing to join
static int seats;                 // how many more workers may join it
static int active;                // workers inside it
static int quit;

static SDL_Thread* workers[MAX_WORKERS];
static int worker_count;
static SDL_AtomicInt busy;        // a call owns the pool
static int thread_limit;

static void run(Job* job)
{
    for (;;)
    {
        int begin = SDL_AddAtomicInt(&job->next, job->batch);

        if (begin >= job->count)
        {
            return;
        }

        job->function(job->context, begin, SDL_min(begin + job->batch, job->count));
    }
}

static int SDLCALL worker(void* data)
{
    (void)data;
    SDL_LockMutex(mutex);

    for (;;)
    {
        while (!quit && (!current || seats == 0))
        {
            SDL_WaitCondition(work_ready, mutex);
        }

        if (quit)
        {
            break;
        }

        // The job lives on its caller's stack : it stays there for as long as `active` counts this thread.
        Job* job = current;
        seats--;
        active++;
        SDL_UnlockMutex(mutex);

        run(job);

        SDL_LockMutex(mutex);
        active--;

        if (active == 0)
        {
            SDL_SignalCondition(work_done);
        }
    }

    SDL_UnlockMutex(mutex);
    return 0;
}

// Called by the pool's owner only (`busy`).
static void start_workers(void)
{
    if (!mutex)
    {
        mutex = SDL_CreateMutex();
        work_ready = SDL_CreateCondition();
        work_done = SDL_CreateCondition();
    }

    int wanted = SDL_clamp(SDL_GetNumLogicalCPUCores() - 1, 0, MAX_WORKERS);

    while (worker_count < wanted)
    {
        SDL_Thread* thread = SDL_CreateThread(worker, "job", NULL);

        if (!thread)
        {
            break;
        }

        workers[worker_count++] = thread;
    }

    DEBUG_LOG("[jobs] %d worker threads\n", worker_count);
}

int jobs_thread_count(void)
{
    int cores = SDL_clamp(SDL_GetNumLogicalCPUCores(), 1, MAX_WORKERS + 1);
    return thread_limit > 0 ? SDL_min(thread_limit, cores) : cores;
}

void jobs_set_thread_limit(int threads)
{
    thread_limit = SDL_max(0, threads);
}

void jobs_parallel_for(int count, int batch, JobFunction function, void* context)
{
    if (count <= 0)
    {
        return;
    }

    batch = SDL_max(1, batch);
    int helpers = SDL_min(jobs_thread_count(), (count - 1) / batch + 1) - 1;

    if (helpers <= 0 || !SDL_CompareAndSwapAtomicInt(&busy, 0, 1))
    {
        function(context, 0, count);
        return;
    }

    if (worker_count == 0)
    {
        start_workers();
    }

    Job job;
    job.function = function;
    job.context = context;
    job.count = count;
    job.batch = batch;
    SDL_SetAtomicInt(&job.next, 0);

    SDL_LockMutex(mutex);
    current = &job;
    seats = SDL_min(helpers, worker_count);

    for (int i = 0; i < seats; i++)
    {
        SDL_SignalCondition(work_ready);
    }

    SDL_UnlockMutex(mutex);

    run(&job);

    // Nothing left to take : closed to the workers still waking up, then done once those inside are.
    SDL_LockMutex(mutex);
    current = NULL;

    while (active > 0)
    {
        SDL_WaitCondition(work_done, mutex);
    }

    SDL_UnlockMutex(mutex);
    SDL_SetAtomicInt(&busy, 0);
}

void jobs_shutdown(void)
{
    if (worker_count == 0)
    {
        return;
    }

    SDL_LockMutex(mutex);
    quit = 1;
    SDL_BroadcastCondition(work_ready);
    SDL_UnlockMutex(mutex);

    for (int i = 0; i < worker_count; i++)
    {
        SDL_WaitThread(workers[i], NULL);
    }

    worker_count = 0;
    quit = 0;

    SDL_DestroyCondition(work_ready);
    SDL_DestroyCondition(work_done);
    SDL_DestroyMutex(mutex);
    mutex = NULL;
}

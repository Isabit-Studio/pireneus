#ifndef _JOBS_H_
#define _JOBS_H_

#ifdef __cplusplus
extern "C" {
#endif

// Work spread over the CPU's cores, for what runs every frame (poses, skinning) : a pool of threads that
// sleep between two calls, where the bake and the environments, which take seconds, create theirs.
//
//     static void work(void* context, int begin, int end) { ... items [begin, end[ ... }
//     jobs_parallel_for(count, 64, work, &context);

typedef void (*JobFunction)(void* context, int begin, int end);

// Runs `function` over [0, count[, `batch` items at a time, on every core, the calling thread included ;
// returns once all of it is done. A single batch, a call from inside a job, or from a second thread while the
// pool is busy, runs on the calling thread alone : it's always safe to call, and never waits for other work.
void jobs_parallel_for(int count, int batch, JobFunction function, void* context);

// At most this many threads per call, the calling one included ; 0 (the default) : one per logical core.
void jobs_set_thread_limit(int threads);
int jobs_thread_count(void); // how many a call uses

void jobs_shutdown(void); // ends the threads ; the next call starts them again

#ifdef __cplusplus
}
#endif

#endif // _JOBS_H_

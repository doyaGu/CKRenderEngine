#include "CKSdlGpuWorker.h"

// The position of a job in a list, or -1.
static int Position(const XArray<CKSdlGpuJob *> &jobs, const CKSdlGpuJob *job)
{
    for (int i = 0; i < jobs.Size(); ++i) {
        if (jobs[i] == job)
            return i;
    }
    return -1;
}

// Removes a job from a list, or returns null.
static CKSdlGpuJob *Take(XArray<CKSdlGpuJob *> &jobs, const CKSdlGpuJob *job)
{
    const int position = Position(jobs, job);
    if (position < 0)
        return nullptr;
    CKSdlGpuJob *taken = jobs[position];
    jobs.RemoveAt(position);
    return taken;
}

bool CKSdlGpuWorker::Start(const char *name, int threads)
{
    if (Running())
        return true;
    Lock = SDL_CreateMutex();
    Work = SDL_CreateCondition();
    Idle = SDL_CreateCondition();
    Done = SDL_CreateCondition();
    Stopping = false;
    threads = threads < 1 ? 1 : threads > MaxThreads ? MaxThreads : threads;
    while (Lock && Work && Idle && Done && ThreadCount < threads) {
        SDL_Thread *thread = SDL_CreateThread(Main, name, this);
        if (!thread)
            break;
        Threads[ThreadCount++] = thread;
    }
    if (Running())
        return true;
    Stop();
    return false;
}

void CKSdlGpuWorker::Stop()
{
    if (Running()) {
        SDL_LockMutex(Lock);
        Stopping = true;
        SDL_BroadcastCondition(Work);
        SDL_UnlockMutex(Lock);
        for (int i = 0; i < ThreadCount; ++i)
            SDL_WaitThread(Threads[i], nullptr);
        ThreadCount = 0;
    }
    for (int i = 0; i < Queued.Size(); ++i)
        delete Queued[i];
    for (int i = 0; i < IdleQueued.Size(); ++i)
        delete IdleQueued[i];
    for (int i = 0; i < Waiting.Size(); ++i)
        delete Waiting[i];
    for (int i = 0; i < Finished.Size(); ++i)
        delete Finished[i];
    Queued.Clear();
    IdleQueued.Clear();
    Waiting.Clear();
    Finished.Clear();
    Active.Clear();
    if (Done)
        SDL_DestroyCondition(Done);
    if (Idle)
        SDL_DestroyCondition(Idle);
    if (Work)
        SDL_DestroyCondition(Work);
    if (Lock)
        SDL_DestroyMutex(Lock);
    Done = Idle = Work = nullptr;
    Lock = nullptr;
}

bool CKSdlGpuWorker::Submit(CKSdlGpuJob *job, CKSdlGpuJobPriority priority, const CKSdlGpuJob *after)
{
    if (!job)
        return false;
    if (!Running()) {
        delete job;
        return false;
    }
    SDL_LockMutex(Lock);
    job->Priority = priority;
    job->After = after && !after->Ran ? after : nullptr;
    if (job->After) {
        Waiting.PushBack(job);
    } else {
        (priority == CKSDLGPU_JOB_IDLE ? IdleQueued : Queued).PushBack(job);
        SDL_SignalCondition(Work);
    }
    SDL_UnlockMutex(Lock);
    return true;
}

bool CKSdlGpuWorker::Promote(const CKSdlGpuJob *job)
{
    if (!Running() || !job)
        return false;
    bool promoted = false;
    SDL_LockMutex(Lock);
    // A waiting job is queued at its priority once the job it waits for has
    // run, so that one is promoted too.
    for (int waiting; (waiting = Position(Waiting, job)) >= 0; job = Waiting[waiting]->After) {
        if (Waiting[waiting]->Priority == CKSDLGPU_JOB_NORMAL)
            continue;
        Waiting[waiting]->Priority = CKSDLGPU_JOB_NORMAL;
        promoted = true;
    }
    const int idle = Position(IdleQueued, job);
    if (idle >= 0) {
        Queued.PushBack(IdleQueued[idle]);
        IdleQueued.RemoveAt(idle);
        promoted = true;
    }
    SDL_UnlockMutex(Lock);
    return promoted;
}

CKSdlGpuJob *CKSdlGpuWorker::Collect()
{
    if (!Running())
        return nullptr;
    CKSdlGpuJob *job = nullptr;
    SDL_LockMutex(Lock);
    if (Finished.Size() != 0) {
        job = Finished.Front();
        Finished.PopFront();
    }
    SDL_UnlockMutex(Lock);
    return job;
}

CKSdlGpuJob *CKSdlGpuWorker::Claim(const CKSdlGpuJob *job)
{
    if (!Running() || !job)
        return nullptr;
    SDL_LockMutex(Lock);
    while (Position(Active, job) >= 0) {
        Claiming = job;
        SDL_WaitCondition(Done, Lock);
    }
    Claiming = nullptr;
    CKSdlGpuJob *claimed = Take(Finished, job);
    if (!claimed) {
        claimed = Take(Queued, job);
        if (!claimed)
            claimed = Take(IdleQueued, job);
        if (claimed) {
            Active.PushBack(claimed);
            SDL_UnlockMutex(Lock);
            claimed->Run();
            SDL_LockMutex(Lock);
            Finish(claimed);
        }
    }
    SDL_UnlockMutex(Lock);
    return claimed;
}

int CKSdlGpuWorker::Pending() const
{
    if (!Running())
        return 0;
    SDL_LockMutex(Lock);
    const int pending = Queued.Size() + IdleQueued.Size() + Waiting.Size() + Active.Size();
    SDL_UnlockMutex(Lock);
    return pending;
}

bool CKSdlGpuWorker::WaitIdle(Sint32 timeoutMs)
{
    if (!Running())
        return true;
    const Uint64 deadline = SDL_GetTicks() + Uint64(timeoutMs < 0 ? 0 : timeoutMs);
    SDL_LockMutex(Lock);
    while (!Idling()) {
        const Uint64 now = SDL_GetTicks();
        if (now >= deadline)
            break;
        SDL_WaitConditionTimeout(Idle, Lock, Sint32(deadline - now));
    }
    const bool idle = Idling();
    SDL_UnlockMutex(Lock);
    return idle;
}

void CKSdlGpuWorker::Release(const CKSdlGpuJob *job)
{
    // Ahead of the queued jobs, in the order they were submitted.
    int front[2] = {};
    for (int i = 0; i < Waiting.Size();) {
        CKSdlGpuJob *waiting = Waiting[i];
        if (waiting->After != job) {
            ++i;
            continue;
        }
        waiting->After = nullptr;
        const bool idle = waiting->Priority == CKSDLGPU_JOB_IDLE;
        (idle ? IdleQueued : Queued).Insert(front[idle]++, waiting);
        Waiting.RemoveAt(i);
        SDL_SignalCondition(Work);
    }
}

void CKSdlGpuWorker::Finish(CKSdlGpuJob *job)
{
    Active.RemoveAt(Position(Active, job));
    job->Ran = true;
    Release(job);
    if (Idling())
        SDL_BroadcastCondition(Idle);
}

bool CKSdlGpuWorker::Idling() const
{
    return Active.Size() == 0 && Queued.Size() == 0 && IdleQueued.Size() == 0 && Waiting.Size() == 0;
}

int SDLCALL CKSdlGpuWorker::Main(void *data)
{
    CKSdlGpuWorker &worker = *static_cast<CKSdlGpuWorker *>(data);
    // Background work must not compete with the render thread.
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    SDL_LockMutex(worker.Lock);
    for (;;) {
        while (!worker.Stopping && worker.Queued.Size() == 0 && worker.IdleQueued.Size() == 0)
            SDL_WaitCondition(worker.Work, worker.Lock);
        if (worker.Stopping)
            break;
        XArray<CKSdlGpuJob *> &queue = worker.Queued.Size() != 0 ? worker.Queued : worker.IdleQueued;
        CKSdlGpuJob *job = queue.Front();
        queue.PopFront();
        worker.Active.PushBack(job);
        SDL_UnlockMutex(worker.Lock);
        job->Run();
        SDL_LockMutex(worker.Lock);
        worker.Finish(job);
        worker.Finished.PushBack(job);
        if (job == worker.Claiming)
            SDL_SignalCondition(worker.Done);
    }
    SDL_UnlockMutex(worker.Lock);
    return 0;
}

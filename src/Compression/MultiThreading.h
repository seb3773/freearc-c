#include "LZMA/Windows/Thread.h"
#include "LZMA/Windows/Synchronization.h"

// Drop PPMd arenas kept on this thread (no-op if this thread never ran PPMd).
void ppmd_release_thread_arenas(void);

using namespace NWindows;
using namespace NWindows::NSynchronization;

// Shorter names
typedef CCriticalSection     Mutex;
typedef CCriticalSectionLock Lock;
typedef CAutoResetEvent      Event;
typedef CManualResetEvent    ManualEvent;
typedef CSemaphore           Semaphore;
typedef CThread              Thread;
#define Signal Set
//#define Wait   Lock

// *************************************************************************************************
// *** Queue with thread-safe Put/Get operations ***************************************************
// *************************************************************************************************
template <class T>
class SyncQueue
{
    Mutex mutex;               // Protects operations on queue
    ManualEvent ObjectAdded;   // Signals that object was added to queue
    T  *a;                     // Array of objects
    int size;                  // Size of array
    int head, tail;            // Indices of queue head and tail

    // Number of objects currently in queue
    int ObjectsInQueue()  {return (tail-head+size) % size;};

public:
    SyncQueue(): a(NULL) {};
    void Close() { FreeAndNil(a); }
    ~SyncQueue() { Close(); }

    // Set queue size - the class relies on assumption that client code
    // will never try to put excessive elements to the queue
    void SetSize (int max_elements)
    {
        Close();
        head = tail = 0;
        size = max_elements+1;   // +1 simplifies distinguishing between full and empty queues
        a = (T*) malloc(size * sizeof(T));
        if (!a) abort();
    }

    // Add object to the queue
    void Put (T o)
    {
        Lock _(mutex);
        if (ObjectsInQueue() == 0)
            ObjectAdded.Signal();
        a[tail] = o;
        tail = (tail+1) % size;
    }

    // Remove object from the queue
    T Get()
    {
        for(;;)
        {
            {
                Lock _(mutex);
                if (ObjectsInQueue() > 0)
                {
                    int tmp = head;
                    head = (head+1) % size;
                    if (ObjectsInQueue() == 0)
                        ObjectAdded.Reset();
                    return a[tmp];
                }
            }
            // Sleep until new object will be added to the queue
            ObjectAdded.Lock();
        }
    }
};


// *************************************************************************************************
// *** Multiple background threads performing process() on enqueued jobs ***************************
// *************************************************************************************************

template <class Job>
struct MultipleProcessingThreads
{
    struct Task         {Job job;  Event *event;};

    int                 NumThreads, MaxJobs;
    Thread*             WorkerThreadsPtr;
    SyncQueue<Task>     WorkerQueue, FinishedQueue;
    SyncQueue<Event*>   FreeEvents;
    Event               WorkerThreadFinished;

    MultipleProcessingThreads()  {NumThreads=MaxJobs=0; WorkerThreadsPtr=NULL;}

    void Put (Job job)
    {
        Event *event = FreeEvents.Get();
        Task task = {job,event};
        WorkerQueue.Put(task);
        FinishedQueue.Put(task);
    }

    Job Get()
    {
        Task task = FinishedQueue.Get();
        task.event->Lock();
        FreeEvents.Put(task.event);
        return task.job;
    }

    void WorkerThread()
    {
        SetCompressionThreadPriority();
        for(;;)
        {
            Task task = WorkerQueue.Get();
            if (task.event==NULL) break;
            task.job.process();
            task.event->Signal();
        }
        WorkerThreadFinished.Signal();
    }

    int start();

    void finish()
    {
        for (int i=0; i<NumThreads; i++) {
            Job job = {0};
            Task task = {job, NULL};
            WorkerQueue.Put(task);
            WorkerThreadFinished.Lock();
        }
        if (WorkerThreadsPtr) {
            for (int i=0; i<NumThreads; i++)
                WorkerThreadsPtr[i].Wait();
            delete[] WorkerThreadsPtr;
            WorkerThreadsPtr = NULL;
        }
        for (int i=0; i<MaxJobs; i++)
            delete FreeEvents.Get();
    }
};

template <class Job>  static DWORD WINAPI
MultipleProcessingThreads_RunWorkerThread (void *param)  {((MultipleProcessingThreads<Job>*)param) -> WorkerThread(); return 0;}

template <class Job>
int MultipleProcessingThreads<Job>::start()
{
    if (MaxJobs<=0 || NumThreads<=0)
        return -1;
    if (NumThreads > 256)
        NumThreads = 256;

    WorkerQueue  .SetSize (MaxJobs+1);
    FinishedQueue.SetSize (MaxJobs);
    FreeEvents   .SetSize (MaxJobs);
    for (int i=0; i<MaxJobs; i++)
        FreeEvents.Put (new Event);

    WorkerThreadsPtr = new Thread[NumThreads];
    int started = 0;
    for (int i=0; i<NumThreads; i++) {
        if (WorkerThreadsPtr[i].Create (MultipleProcessingThreads_RunWorkerThread<Job>, this))
            started++;
    }
    if (started == 0) {
        delete[] WorkerThreadsPtr;
        WorkerThreadsPtr = NULL;
        for (int i=0; i<MaxJobs; i++)
            delete FreeEvents.Get();
        NumThreads = 0;
        return -1;
    }
    NumThreads = started;

    return 0;
}



#ifndef MULTI_THREADING_BASICS
// *************************************************************************************************
// *** Multithreading block-wise compressor or decompressor ****************************************
// *************************************************************************************************

// Basic task structure
struct BaseTask
{
    CALLBACK_FUNC*   callback;        // I/O callback
    void*            auxdata;         // and its additional parameter
    int              errcode;         // Error code to return or 0
    int              NumThreads;      // Total amount of threads, including extra threads for I/O buffering
    Semaphore        LimitThreads;    // Limits number of threads doing compression
    Event            Finished;        // Signals that all compressed data was written

    // Update operation errcode
    virtual int SetErrCode (int e)
    {
#if defined(__GNUC__) || defined(__clang__)
        if (e < 0) {
            int expected = 0;
            __atomic_compare_exchange_n (&errcode, &expected, e, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
#else
        if (e<0 && errcode==0)  errcode = e;
#endif
        return e;
    }
    int GetErrCode () const
    {
#if defined(__GNUC__) || defined(__clang__)
        return __atomic_load_n (&errcode, __ATOMIC_ACQUIRE);
#else
        return errcode;
#endif
    }

    virtual ~BaseTask() {};
};

// One worker thread
struct WorkerThread
{
    BaseTask *task;                   // Task to which this job belongs
    Event  StartOperation;            // Signals that data are ready to be processed
    Event  OperationFinished;         // Signals that data were processed and need to be flushed
    Event  Finished;                  // Signals that all compressed data was written
    CThread Thread;                   // OS thread handle joined during WaitJobsFinished()
    char*  InBuf;                     // Buffer pointing to input (original) data
    char*  OutBuf;                    // Buffer pointing to output (processed) data
    volatile int InSize;              // Amount of data in inbuf
    volatile int OutSize;             // Amount of data in outbuf
    bool   Running;                   // True iff worker thread was started

    virtual int  init()        {return 0;}    // Initialize job
    virtual int  process()     {return 0;}    // Perform one operation
    virtual int  after_write() {return 0;}    // Cleanup after processed data was written
    virtual int  done()        {return 0;}    // Final cleanup
    virtual void run()                        // Thread function performing process() on each input block
    {
        for(;;)
        {
            StartOperation.Lock();                    // wait for data to process
            ////int InSize = job->InSize;  - the same insize should be inside process()
            if (InSize <= 0)  break;                  // signal to finish thread execution and release resources
            task->LimitThreads.Lock();                // wait for compression slot
            task->SetErrCode (OutSize = process());   // process data and save errcode/outsize
            task->LimitThreads.Release();             // release compression slot
            OperationFinished.Signal();               // signal to Writer thread
        }
        done();
        ppmd_release_thread_arenas();             // free this worker's PPMd arena before the next solid block
        Finished.Signal();
    }
    virtual ~WorkerThread() {};
};

template <class Job>
struct MTCompressor : BaseTask
{
    Job*             jobs;            // Full list of jobs created
    SyncQueue<Job*>  WriterJobs;      // Queue of jobs for Writer thread, ordered by input chunks
    SyncQueue<Job*>  FreeJobs;        // Queue of free jobs

    MTCompressor() : jobs(NULL) {}

    virtual int  run();               // Main function performing m/t work
    virtual int  main_cycle() = 0;    // Main user cycle
    virtual int  GetWorkerThreads()          {return GetCompressionThreads();}
    virtual int  GetNumExtraBuffers(int w)   {return w/2 + 1;}
    virtual void WriterThread();      // Thread that saves compressed data to disk
    virtual void WaitJobsFinished();  // Wait until all data are written and compression resources are freed
    virtual void CreateJobs();        // Create all required threads
    virtual ~MTCompressor() { WriterJobs.Close(); FreeJobs.Close(); };
};

static DWORD WINAPI RunWorkerThread (void *param)  {((WorkerThread*)               param) -> run();          return 0;}
static DWORD WINAPI RunWriterThread (void *param)  {((MTCompressor<WorkerThread>*) param) -> WriterThread(); return 0;}

template <class Job>
int MTCompressor<Job>::run()
{
#if defined(__GNUC__) || defined(__clang__)
    __atomic_store_n (&errcode, 0, __ATOMIC_RELEASE);
#else
    errcode = 0;
#endif
    CreateJobs();
    if (GetErrCode() == 0)
    {
        CThread t;
        if (!t.Create(RunWriterThread, this)) {
            SetErrCode(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
        } else {
            // Perform (de)compression cycle
            SetErrCode(main_cycle());
            // Wait for Writer thread to finish
            WriterJobs.Put(NULL);
            Finished.Lock();
            t.Wait();
        }
    }
    WaitJobsFinished();
    LimitThreads.Close();
    delete [] jobs;
    jobs = NULL;
    return GetErrCode();  // return error code or 0
}

template <class Job>
void MTCompressor<Job>::WriterThread()
{
#ifdef FREEARC_DLL
    if (!jmpready && setjmp(jumper) != 0) {
        jmpready = FALSE;
        SetErrCode(FREEARC_ERRCODE_BAD_COMPRESSED_DATA);
    } else {
        jmpready = TRUE;
#endif
    for(;;)
    {
        // Acquire next writer job
        Job *job = WriterJobs.Get();
        // Break on EOF/error
        if (job==NULL  ||  job->InSize <= 0)
            break;
        // Wait until (de)compression will be finished
        job->OperationFinished.Lock();
        if (job->OutSize < 0)
            break;
        // Записать сжатый блок и выйти, если при записи произошла ошибка/больше данных не нужно
        if (SetErrCode(callback("write", job->OutBuf, job->OutSize, auxdata)) < 0)
            break;
        // After-write cleanup
        if (SetErrCode(job->after_write()) < 0)
            break;
        // Make thread available for next compression job
        FreeJobs.Put(job);
    }
#ifdef FREEARC_DLL
        jmpready = FALSE;
    }
#endif
    FreeJobs.Put(NULL);
    Finished.Signal();
}

template <class Job>
void MTCompressor<Job>::WaitJobsFinished()
{
    if (!jobs) return;
    for (int i=0; i < NumThreads; i++)
    {
        if (!jobs[i].Running) continue;
        jobs[i].InSize = 0;
        jobs[i].StartOperation.Signal();
        jobs[i].Finished.Lock();
        jobs[i].Thread.Wait();
    }
}

template <class Job>
void MTCompressor<Job>::CreateJobs ()
{
    int CompressionThreads = mymax (1, mymin (256, GetWorkerThreads()));
    int ExtraBuffers       = mymax (0, mymin (256, GetNumExtraBuffers (CompressionThreads)));
    // Semaphore limiting amount of threads doing (de)compression
    LimitThreads.Create (CompressionThreads, CompressionThreads);

    // Total amount of threads, including extra threads for I/O buffering
    NumThreads = CompressionThreads + ExtraBuffers;
    if (NumThreads <= 0 || NumThreads > 512) {
        SetErrCode (FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
        return;
    }
    WriterJobs.SetSize(NumThreads+1);      // +1 for NULL job at EOF
    FreeJobs.  SetSize(NumThreads+1);
    jobs = new Job[NumThreads];

    int threads = 0;
    for (int i=0; i < NumThreads; i++)
    {
        Job *job = &jobs[i];
        job->task = this;
        job->Running = false;
        if (job->init() >= 0)
        {
            if (job->Thread.Create (RunWorkerThread, job)) {
                job->Running = true;
                threads++;
                FreeJobs.Put(job);
            } else {
                SetErrCode (job->done());
            }
        }
        else
        {   // Free memory because thread (that will free memory before exit) was not created
            SetErrCode (job->done());
        }
    }

    if (threads==0)  SetErrCode (FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);   ////
}

#endif  // !MULTI_THREADING_BASICS


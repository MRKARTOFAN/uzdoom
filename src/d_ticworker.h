/*
** d_ticworker.h
**
** [Karto] Runs the world tick (P_Ticker) on one persistent thread while the main thread keeps drawing the last publish;
** everything else of a tic stays on the main thread in serial order.
*/

#pragma once

#include <atomic>

// [Karto] True while a handed-over tic runs or waits to be collected; the main thread must not touch play state then.
extern std::atomic<bool> TicWorkerBusy;

bool TicWorkerOnThread();
void TicWorkerStart(void (*job)());
// [Karto] Non-blocking: true once the job finished (rethrows the job's exception on the calling thread).
bool TicWorkerPoll();
bool TicWorkerFinished();
void TicWorkerWait();
// [Karto] Blocks until the handed-over job finished, without collecting it (TicWorkerPoll then returns true).
void TicWorkerWaitFinished();
// [Karto] As TicWorkerWaitFinished, but gives up after the given time; true when the job finished.
bool TicWorkerWaitFinishedFor(double ms);
void TicWorkerShutdown();
// [Karto] After an error: finishes the worker's tic, drops the rest of the batch and returns the scheduler to its start state.
void TicWorkerReset();

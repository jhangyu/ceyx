/*****************************************************************************/
// Ceyx addition to the DNG SDK: work items shared out among a host's
// area-task threads (the parallel lossless JPEG decode, the parallel file
// read).
/*****************************************************************************/

#ifndef __dng_parallel_items__
#define __dng_parallel_items__

/*****************************************************************************/

#include "dng_area_task.h"
#include "dng_host.h"
#include "dng_point.h"
#include "dng_rect.h"
#include "dng_utils.h"

#include <atomic>
#include <functional>

/*****************************************************************************/

// Runs work (item, thread) for every item, the items shared out among at
// most "threads" of the host's area-task threads (thread below threads).

class dng_parallel_items_task : public dng_area_task
	{

	private:

		const uint32 fCount;

		const std::function<void (uint32, uint32)> &fWork;

		std::atomic<uint32> fNext;

	public:

		dng_parallel_items_task (uint32 count,
								 uint32 threads,
								 const std::function<void (uint32, uint32)> &work)

			:	fCount (count)
			,	fWork  (work)
			,	fNext  (0)

			{
			fMaxThreads  = threads;
			fMinTaskArea = 16 * 16;
			fUnitCell    = dng_point (16, 16);
			fMaxTileSize = dng_point (16, 16);
			}

		virtual void Process (uint32 threadIndex,
							  const dng_rect & /* tile */,
							  dng_abort_sniffer * /* sniffer */)
			{

			for (uint32 item = fNext++; item < fCount; item = fNext++)
				{
				fWork (item, threadIndex);
				}

			}

	};

/*****************************************************************************/

// The threads for "count" items: the host's area-task threads, at most one
// per item.

inline uint32 ParallelItemThreads (dng_host &host,
								   uint32 count)
	{
	return Max_uint32 (1, Min_uint32 (count, host.PerformAreaTaskThreads ()));
	}

/*****************************************************************************/

inline void RunParallelItems (dng_host &host,
							  uint32 count,
							  uint32 threads,
							  const std::function<void (uint32, uint32)> &work)
	{

	dng_parallel_items_task task (count, threads, work);

	host.PerformAreaTask (task, dng_rect (0, 0, 16, 16 * (int32) threads));

	}

inline void RunParallelItems (dng_host &host,
							  uint32 count,
							  const std::function<void (uint32, uint32)> &work)
	{
	RunParallelItems (host, count, ParallelItemThreads (host, count), work);
	}

/*****************************************************************************/

#endif

/*****************************************************************************/

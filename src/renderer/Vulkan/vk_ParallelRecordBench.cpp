// Copyright (C) 2026 DarkMatter Productions
//

#ifdef OPENQ4_RENDERER_VK_MODULE

#include "../../idlib/precompiled.h"
#pragma hdrstop

#include "../tr_local.h"

#include <atomic>
#include <chrono>
#include <vector>

#include "volk.h"

#include "VulkanDevice.h"
#include "vk_ParallelRecordBench.h"
#include "VulkanParallelRecordMath.h"

/*
===============================================================================

	vkParallelRecordBench: recording time against draw and worker count (VK-09)

	The command draws one frame to learn how long each pass's list is and a
	second one to measure the longest of each. The worker counts of one draw
	count take turns inside every iteration, so load from other programs falls
	on all of them alike.

	Between two passes of a frame the backend works alone for longer than an
	idle worker spins, so a real pass finds its workers asleep. Waking them is
	most of the price of a short list. The caller therefore waits before every
	measurement until they sleep again.

	Not in the times: building the list, which both ways need, and changing the
	render scope around vkCmdExecuteCommands. The report has that second part as
	executeUs, from the two frames' own passes, and counts it in the break-even.

===============================================================================
*/

static const int RECORD_BENCH_MAX_COUNTS = 12;
static const int RECORD_BENCH_MAX_ITEMS = 65536;
static const int RECORD_BENCH_MAX_ITERATIONS = 1000;
static const int RECORD_BENCH_IDLE_US = 200;	// well above the default of jobs_spinMicroseconds

static const char *const recordBenchPassNames[ VK_PARALLEL_PASS_KIND_COUNT ] = {
	"shproj", "shpoint", "depth", "inter"
};

typedef enum {
	RECORD_BENCH_IDLE = 0,
	RECORD_BENCH_SURVEY,		// note the longest list of each pass
	RECORD_BENCH_MEASURE		// measure a list of that length
} recordBenchPhase_t;

typedef struct recordBenchRow_s {
	int			items;
	int			workers;
	double		p50Us;			// fork to join, or the plain call for one worker
	double		p95Us;
	double		minUs;
	double		busyUs;			// p50 of the time all command buffers took together
	double		longestUs;		// p50 of the slowest command buffer
} recordBenchRow_t;

typedef struct recordBenchPass_s {
	bool		wanted;
	bool		measured;
	bool		failed;
	int			sourceItems;	// of the longest list surveyed, then of the list measured
	int			itemBytes;
	double		executeUs;		// scope change and vkCmdExecuteCommands, mean of the passes these frames drew
	idList<recordBenchRow_t> rows;
} recordBenchPass_t;

// Written by the command on the main thread while no frame is in flight, read
// and filled in by the backend during the frames the command draws.
static struct {
	std::atomic<int>	phase;
	int					itemCounts[ RECORD_BENCH_MAX_COUNTS ];
	int					numItemCounts;
	int					workerCounts[ RECORD_BENCH_MAX_COUNTS ];
	int					numWorkerCounts;
	int					iterations;
	// p50 with nothing to do: workers asleep, and still awake from the last time
	double				forkJoinUs[ VK_MAX_PARALLEL_RECORD_WORKERS + 1 ];
	double				forkJoinAwakeUs[ VK_MAX_PARALLEL_RECORD_WORKERS + 1 ];
	recordBenchPass_t	passes[ VK_PARALLEL_PASS_KIND_COUNT ];
} recordBench;

typedef struct recordBenchJob_s {
	const vkParallelBucketRange_t *	buckets;
	const VkCommandBuffer *			cmds;
	const VkCommandBufferInheritanceRenderingInfo *inheritRender;
	vkRecordBenchFn_t				record;
	const void *					state;
	const void *					items;
	double							bucketUs[ VK_MAX_PARALLEL_RECORD_WORKERS ];
	bool							bucketOk[ VK_MAX_PARALLEL_RECORD_WORKERS ];
} recordBenchJob_t;

static double RecordBench_Us( const std::chrono::steady_clock::time_point &begin ) {
	return std::chrono::duration<double, std::micro>( std::chrono::steady_clock::now() - begin ).count();
}

// Busy like the backend between two passes, until idle workers sleep.
static void RecordBench_LetWorkersSleep( void ) {
	const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
	while ( RecordBench_Us( begin ) < RECORD_BENCH_IDLE_US ) {
	}
}

bool VK_RecordBench_Armed( void ) {
	return recordBench.phase.load( std::memory_order_relaxed ) != RECORD_BENCH_IDLE;
}

static void RecordBench_RecordBucket( recordBenchJob_t &job, int bucket ) {
	const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
	VkCommandBufferInheritanceInfo inheritInfo;
	VkCommandBufferBeginInfo beginInfo;
	VK_ParallelRecord_BuildInheritance( *job.inheritRender, inheritInfo, beginInfo );
	job.bucketOk[ bucket ] = false;
	if ( vkBeginCommandBuffer( job.cmds[ bucket ], &beginInfo ) == VK_SUCCESS ) {
		const int first = job.buckets[ bucket ].first;
		job.record( job.cmds[ bucket ], job.state, job.items, first, first + job.buckets[ bucket ].count );
		job.bucketOk[ bucket ] = vkEndCommandBuffer( job.cmds[ bucket ] ) == VK_SUCCESS;
	}
	job.bucketUs[ bucket ] = RecordBench_Us( begin );
}

static void RecordBench_RecordJob( const idFrameJobContext &ctx ) {
	for ( int bucket = ctx.rangeStart; bucket < ctx.rangeEnd; ++bucket ) {
		RecordBench_RecordBucket( *static_cast<recordBenchJob_t *>( ctx.data ), bucket );
	}
}

static void RecordBench_EmptyJob( const idFrameJobContext &ctx ) {
	(void)ctx;
}

// What waking the workers and waiting for them costs with nothing to record.
static void RecordBench_MeasureForkJoin( void ) {
	for ( int w = 0; w < recordBench.numWorkerCounts; ++w ) {
		const int workers = recordBench.workerCounts[ w ];
		std::vector<double> asleep, awake;
		for ( int i = 0; i < recordBench.iterations && workers > 1; ++i ) {
			RecordBench_LetWorkersSleep();
			for ( std::vector<double> *samples : { &asleep, &awake } ) {
				const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
				common->RunFrameParallelForNamed( workers, RecordBench_EmptyJob, NULL, 1, JOB_LANE_FOREGROUND,
						"VkRecordBenchEmpty", JOB_TRACE_CAT_VULKAN );
				samples->push_back( RecordBench_Us( begin ) );
			}
		}
		recordBench.forkJoinUs[ workers ] = VK_RecordBench_Percentile( asleep, 0.5 );
		recordBench.forkJoinAwakeUs[ workers ] = VK_RecordBench_Percentile( awake, 0.5 );
	}
}

// Returns false when the driver refused a command buffer.
static bool RecordBench_MeasureItems( const VkCommandPool *pools, const VkCommandBuffer *cmds, recordBenchJob_t &job,
		int itemCount, idList<recordBenchRow_t> &rows ) {
	std::vector<double> wall[ RECORD_BENCH_MAX_COUNTS ], busy[ RECORD_BENCH_MAX_COUNTS ], longest[ RECORD_BENCH_MAX_COUNTS ];
	// The first rounds grow the command pools to their final size.
	const int warmup = Max( 4, recordBench.iterations / 8 );
	for ( int i = 0; i < warmup + recordBench.iterations; ++i ) {
		for ( int turn = 0; turn < recordBench.numWorkerCounts; ++turn ) {
			const int w = ( turn + i ) % recordBench.numWorkerCounts;
			const int workers = recordBench.workerCounts[ w ];
			vkParallelBucketRange_t buckets[ VK_MAX_PARALLEL_RECORD_WORKERS ];
			int bucketCount = 1;
			buckets[ 0 ].first = 0;
			buckets[ 0 ].count = itemCount;
			if ( workers > 1 ) {
				bucketCount = VK_ParallelRecord_ComputeBuckets( itemCount, 1, workers, buckets );
			}
			job.buckets = buckets;
			job.cmds = cmds;
			RecordBench_LetWorkersSleep();
			const std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
			if ( workers > 1 ) {
				common->RunFrameParallelForNamed( bucketCount, RecordBench_RecordJob, &job, 1, JOB_LANE_FOREGROUND,
						"VkRecordBench", JOB_TRACE_CAT_VULKAN );
			} else {
				RecordBench_RecordBucket( job, 0 );
			}
			const double wallUs = RecordBench_Us( begin );
			double busyUs = 0.0, longestUs = 0.0;
			bool ok = bucketCount == workers;
			for ( int b = 0; b < bucketCount; ++b ) {
				ok = ok && job.bucketOk[ b ];
				busyUs += job.bucketUs[ b ];
				longestUs = Max( longestUs, job.bucketUs[ b ] );
				ok = vkResetCommandPool( vkCtx.device, pools[ b ], 0 ) == VK_SUCCESS && ok;
			}
			if ( !ok ) {
				return false;
			}
			if ( i >= warmup ) {
				wall[ w ].push_back( wallUs );
				busy[ w ].push_back( busyUs );
				longest[ w ].push_back( longestUs );
			}
		}
	}
	for ( int w = 0; w < recordBench.numWorkerCounts; ++w ) {
		recordBenchRow_t row;
		row.items = itemCount;
		row.workers = recordBench.workerCounts[ w ];
		row.p50Us = VK_RecordBench_Percentile( wall[ w ], 0.5 );
		row.p95Us = VK_RecordBench_Percentile( wall[ w ], 0.95 );
		row.minUs = VK_RecordBench_Percentile( wall[ w ], 0.0 );
		row.busyUs = VK_RecordBench_Percentile( busy[ w ], 0.5 );
		row.longestUs = VK_RecordBench_Percentile( longest[ w ], 0.5 );
		rows.Append( row );
	}
	return true;
}

static bool RecordBench_Measure( recordBenchPass_t &pass, const VkCommandBufferInheritanceRenderingInfo &inheritRender,
		vkRecordBenchFn_t record, const void *state, const void *items, int itemCount, int itemBytes ) {
	int poolCount = 1, maxItems = 1;
	for ( int w = 0; w < recordBench.numWorkerCounts; ++w ) {
		poolCount = Max( poolCount, recordBench.workerCounts[ w ] );
	}
	for ( int n = 0; n < recordBench.numItemCounts; ++n ) {
		maxItems = Max( maxItems, recordBench.itemCounts[ n ] );
	}

	VkCommandPool pools[ VK_MAX_PARALLEL_RECORD_WORKERS ] = {};
	VkCommandBuffer cmds[ VK_MAX_PARALLEL_RECORD_WORKERS ] = {};
	bool ok = true;
	for ( int p = 0; p < poolCount && ok; ++p ) {
		VkCommandPoolCreateInfo cpci;
		memset( &cpci, 0, sizeof( cpci ) );
		cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		cpci.queueFamilyIndex = vkCtx.graphicsQueueFamily;
		ok = vkCreateCommandPool( vkCtx.device, &cpci, NULL, &pools[ p ] ) == VK_SUCCESS;
		if ( ok ) {
			VkCommandBufferAllocateInfo cbai;
			memset( &cbai, 0, sizeof( cbai ) );
			cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			cbai.commandPool = pools[ p ];
			cbai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
			cbai.commandBufferCount = 1;
			ok = vkAllocateCommandBuffers( vkCtx.device, &cbai, &cmds[ p ] ) == VK_SUCCESS;
		}
	}

	if ( ok ) {
		idList<byte> tiled;
		tiled.SetNum( maxItems * itemBytes );
		for ( int i = 0; i < maxItems; ++i ) {
			memcpy( tiled.Ptr() + i * itemBytes, static_cast<const byte *>( items ) + ( i % itemCount ) * itemBytes, itemBytes );
		}
		recordBenchJob_t job;
		memset( &job, 0, sizeof( job ) );
		job.inheritRender = &inheritRender;
		job.record = record;
		job.state = state;
		job.items = tiled.Ptr();
		for ( int n = 0; n < recordBench.numItemCounts && ok; ++n ) {
			ok = RecordBench_MeasureItems( pools, cmds, job, recordBench.itemCounts[ n ], pass.rows );
		}
	}
	for ( int p = 0; p < poolCount; ++p ) {
		if ( pools[ p ] != VK_NULL_HANDLE ) {
			vkDestroyCommandPool( vkCtx.device, pools[ p ], NULL );
		}
	}
	return ok;
}

void VK_RecordBench_Offer( vkParallelPassKind_t kind, const VkCommandBufferInheritanceRenderingInfo &inheritRender,
		vkRecordBenchFn_t record, const void *state, const void *items, int itemCount, int itemBytes ) {
	const int phase = recordBench.phase.load( std::memory_order_acquire );
	if ( phase == RECORD_BENCH_IDLE || itemCount <= 0 ) {
		return;
	}
	recordBenchPass_t &pass = recordBench.passes[ kind ];
	if ( !pass.wanted || pass.measured || pass.failed ) {
		return;
	}
	if ( phase == RECORD_BENCH_SURVEY ) {
		pass.sourceItems = Max( pass.sourceItems, itemCount );
		return;
	}
	// The scene moved on by a frame, so accept a list of nearly that length.
	if ( itemCount * 4 < pass.sourceItems * 3 ) {
		return;
	}
	pass.sourceItems = itemCount;
	pass.itemBytes = itemBytes;
	if ( RecordBench_Measure( pass, inheritRender, record, state, items, itemCount, itemBytes ) ) {
		pass.measured = true;
	} else {
		pass.failed = true;
		pass.rows.Clear();
	}
}

static int RecordBench_ParseCounts( const char *text, int minimum, int maximum, int *counts ) {
	int num = 0;
	while ( *text != '\0' && num < RECORD_BENCH_MAX_COUNTS ) {
		const int value = idMath::ClampInt( minimum, maximum, atoi( text ) );
		bool known = false;
		for ( int i = 0; i < num; ++i ) {
			known |= counts[ i ] == value;
		}
		if ( !known ) {
			counts[ num++ ] = value;
		}
		text = strchr( text, ',' );
		if ( text == NULL ) {
			break;
		}
		++text;
	}
	return num;
}

static void RecordBench_Report( idStr &json ) {
	VkPhysicalDeviceProperties properties;
	vkGetPhysicalDeviceProperties( vkCtx.physicalDevice, &properties );
	idStr device = properties.deviceName;
	device.Replace( "\\", "/" );
	device.Replace( "\"", "'" );
	json += "{\n\t\"schema\": \"openq4-vulkan-record-bench-1\",\n";
	json += va( "\t\"device\": \"%s\",\n\t\"driverVersion\": %u,\n", device.c_str(), properties.driverVersion );
	json += va( "\t\"recordingThreads\": %d,\n\t\"iterations\": %d,\n",
			common->GetParallelWorkerCountForLane( JOB_LANE_FOREGROUND ) + 1, recordBench.iterations );
	bool firstEntry = true;
	for ( const bool awake : { false, true } ) {
		json += awake ? "\t\"forkJoinAwakeUs\": {" : "\t\"forkJoinUs\": {";
		firstEntry = true;
		for ( int w = 0; w < recordBench.numWorkerCounts; ++w ) {
			const int workers = recordBench.workerCounts[ w ];
			if ( workers > 1 ) {
				const double us = awake ? recordBench.forkJoinAwakeUs[ workers ] : recordBench.forkJoinUs[ workers ];
				json += va( "%s\"%d\": %.3f", firstEntry ? " " : ", ", workers, us );
				common->Printf( "vkParallelRecordBench fork and join workers=%d %s p50=%.1f us\n", workers, awake ? "awake" : "asleep", us );
				firstEntry = false;
			}
		}
		json += " },\n";
	}
	json += "\t\"passes\": [";
	bool firstPass = true;
	for ( int kind = 0; kind < VK_PARALLEL_PASS_KIND_COUNT; ++kind ) {
		const recordBenchPass_t &pass = recordBench.passes[ kind ];
		if ( !pass.wanted ) {
			continue;
		}
		json += va( "%s\n\t\t{\n\t\t\t\"pass\": \"%s\",\n\t\t\t\"state\": \"%s\",\n\t\t\t\"sourceItems\": %d,\n\t\t\t\"itemBytes\": %d,\n\t\t\t\"executeUs\": %.3f,\n\t\t\t\"rows\": [",
				firstPass ? "" : ",", recordBenchPassNames[ kind ],
				pass.measured ? "measured" : pass.failed ? "failed" : "no-list", pass.sourceItems, pass.itemBytes, pass.executeUs );
		firstPass = false;
		if ( !pass.measured ) {
			common->Printf( "vkParallelRecordBench %s: %s\n", recordBenchPassNames[ kind ],
					pass.failed ? "the driver refused a command buffer" : "this view records no such list" );
		}
		std::vector<vkRecordBenchPoint_t> points;
		for ( int r = 0; r < pass.rows.Num(); ++r ) {
			const recordBenchRow_t &row = pass.rows[ r ];
			points.push_back( { row.items, row.workers, row.p50Us } );
		}
		for ( int r = 0; r < pass.rows.Num(); ++r ) {
			const recordBenchRow_t &row = pass.rows[ r ];
			double serialUs = 0.0;
			for ( const vkRecordBenchPoint_t &point : points ) {
				if ( point.items == row.items && point.workers == 1 ) {
					serialUs = point.us;
				}
			}
			const double speedup = row.p50Us > 0.0 ? serialUs / row.p50Us : 0.0;
			const double nsPerDraw = row.p50Us * 1000.0 / row.items;
			json += va( "%s\n\t\t\t\t{ \"draws\": %d, \"workers\": %d, \"p50Us\": %.3f, \"p95Us\": %.3f, \"minUs\": %.3f, \"busyUs\": %.3f, \"longestUs\": %.3f, \"nsPerDraw\": %.2f, \"speedup\": %.3f }",
					r > 0 ? "," : "", row.items, row.workers, row.p50Us, row.p95Us, row.minUs, row.busyUs, row.longestUs, nsPerDraw, speedup );
			common->Printf( "vkParallelRecordBench %s draws=%d workers=%d p50=%.1f us p95=%.1f min=%.1f busy=%.1f longest=%.1f ns/draw=%.1f speedup=%.2f\n",
					recordBenchPassNames[ kind ], row.items, row.workers, row.p50Us, row.p95Us, row.minUs, row.busyUs, row.longestUs, nsPerDraw, speedup );
		}
		json += "\n\t\t\t],\n\t\t\t\"breakEvenDraws\": {";
		firstEntry = true;
		for ( int w = 0; w < recordBench.numWorkerCounts && pass.measured; ++w ) {
			const int workers = recordBench.workerCounts[ w ];
			if ( workers > 1 ) {
				const int breakEven = VK_RecordBench_BreakEven( points, workers, pass.executeUs );
				json += va( "%s\"%d\": %d", firstEntry ? " " : ", ", workers, breakEven );
				common->Printf( "vkParallelRecordBench %s workers=%d break-even=%d draws\n", recordBenchPassNames[ kind ], workers, breakEven );
				firstEntry = false;
			}
		}
		json += " },\n\t\t\t\"serialFraction\": {";
		firstEntry = true;
		for ( int n = 0; n < recordBench.numItemCounts && pass.measured; ++n ) {
			const double fraction = VK_RecordBench_SerialFraction( points, recordBench.itemCounts[ n ] );
			json += va( "%s\"%d\": %.4f", firstEntry ? " " : ", ", recordBench.itemCounts[ n ], fraction );
			common->Printf( "vkParallelRecordBench %s draws=%d serial fraction=%.3f\n", recordBenchPassNames[ kind ], recordBench.itemCounts[ n ], fraction );
			firstEntry = false;
		}
		json += " }\n\t\t}";
	}
	json += "\n\t]\n}\n";
}

/*
====================
R_RendererVulkanParallelRecordBench_f
====================
*/
void R_RendererVulkanParallelRecordBench_f( const idCmdArgs &args ) {
	// The console splits a list at its commas: join it again.
	idStr line = args.Args();
	line.Replace( " ,", "," );
	line.Replace( ", ", "," );
	idStrList words;
	for ( const char *at = line.c_str(); *at != '\0'; ) {
		while ( *at == ' ' ) {
			++at;
		}
		const char *end = strchr( at, ' ' );
		const int length = end != NULL ? static_cast<int>( end - at ) : idStr::Length( at );
		if ( length > 0 ) {
			words.Append( idStr( at, 0, length ) );
		}
		at += length;
	}
	int wantedPasses = 0;
	for ( int kind = 0; kind < VK_PARALLEL_PASS_KIND_COUNT; ++kind ) {
		recordBenchPass_t &pass = recordBench.passes[ kind ];
		const idStr list = words.Num() > 0 ? idStr( "," ) + words[ 0 ] + "," : idStr();
		pass.wanted = list.Icmp( ",all," ) == 0
				|| list.Find( va( ",%s,", recordBenchPassNames[ kind ] ), false ) >= 0;
		pass.measured = pass.failed = false;
		pass.sourceItems = pass.itemBytes = 0;
		pass.executeUs = 0.0;
		pass.rows.Clear();
		wantedPasses += pass.wanted ? 1 : 0;
	}
	if ( wantedPasses == 0 ) {
		common->Printf( "usage: vkParallelRecordBench <depth,inter,shproj,shpoint|all> [draws,...] [workers,...] [iterations] [json file]\n"
				"records the current view's own draw lists, repeated to each draw count, with each number of workers\n" );
		return;
	}
	recordBench.numItemCounts = RecordBench_ParseCounts( words.Num() > 1 ? words[ 1 ].c_str() : "256,512,1024,2048,4096,8192",
			static_cast<int>( VK_MAX_PARALLEL_RECORD_WORKERS ), RECORD_BENCH_MAX_ITEMS, recordBench.itemCounts );
	// One worker is what every other count is compared with.
	const idStr workerList = idStr( "1," ) + ( words.Num() > 2 ? words[ 2 ].c_str() : "2,3,4,6,8,12,16" );
	recordBench.numWorkerCounts = RecordBench_ParseCounts( workerList.c_str(),
			1, static_cast<int>( VK_MAX_PARALLEL_RECORD_WORKERS ), recordBench.workerCounts );
	recordBench.iterations = idMath::ClampInt( 3, RECORD_BENCH_MAX_ITERATIONS, words.Num() > 3 ? atoi( words[ 3 ] ) : 64 );

	R_RenderThread_Sync( "record bench" );
	if ( !VK_Device_ParallelRecordActive() || tr.primaryWorld == NULL || session == NULL ) {
		common->Warning( "vkParallelRecordBench: needs a running map, r_vkParallelRecord 1 and job system workers" );
		return;
	}
	RecordBench_MeasureForkJoin();
	const vkParallelRecordStats_t before = VK_Device_ParallelRecordStats();
	for ( int phase = RECORD_BENCH_SURVEY; phase <= RECORD_BENCH_MEASURE; ++phase ) {
		recordBench.phase.store( phase, std::memory_order_release );
		session->UpdateScreen();
		R_RenderThread_Sync( "record bench" );
	}
	recordBench.phase.store( RECORD_BENCH_IDLE, std::memory_order_release );
	const vkParallelRecordStats_t after = VK_Device_ParallelRecordStats();
	for ( int kind = 0; kind < VK_PARALLEL_PASS_KIND_COUNT; ++kind ) {
		const uint64_t passes = after.passesRecorded[ kind ] - before.passesRecorded[ kind ];
		if ( passes > 0 ) {
			recordBench.passes[ kind ].executeUs = static_cast<double>( after.executeUs[ kind ] - before.executeUs[ kind ] ) / static_cast<double>( passes );
		}
	}

	idStr json;
	RecordBench_Report( json );
	if ( words.Num() > 4 ) {
		if ( fileSystem->WriteFile( words[ 4 ], json.c_str(), json.Length(), "fs_savepath" ) == json.Length() ) {
			common->Printf( "vkParallelRecordBench: wrote %s\n", words[ 4 ].c_str() );
		} else {
			common->Warning( "vkParallelRecordBench: cannot write %s", words[ 4 ].c_str() );
		}
	}
}

#endif /* OPENQ4_RENDERER_VK_MODULE */

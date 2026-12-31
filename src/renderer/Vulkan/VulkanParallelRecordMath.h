// Copyright (C) 2026 DarkMatter Productions
//

#ifndef __VULKAN_PARALLEL_RECORD_MATH_H__
#define __VULKAN_PARALLEL_RECORD_MATH_H__

#include <algorithm>
#include <vector>

/*
===============================================================================

	What vkParallelRecordBench (vk_ParallelRecordBench.cpp) makes of its timings.
	No Vulkan and no engine types, so the native test covers it.

===============================================================================
*/

// One measured point: `items` draws recorded into `workers` command buffers.
struct vkRecordBenchPoint_t {
	int			items;
	int			workers;
	double		us;
};

// Nearest-rank percentile, fraction in 0..1. Sorts the samples.
static inline double VK_RecordBench_Percentile( std::vector<double> &samples, double fraction ) {
	if ( samples.empty() ) {
		return 0.0;
	}
	std::sort( samples.begin(), samples.end() );
	const double clamped = fraction < 0.0 ? 0.0 : fraction > 1.0 ? 1.0 : fraction;
	const size_t rank = static_cast<size_t>( clamped * static_cast<double>( samples.size() - 1 ) + 0.5 );
	return samples[ rank ];
}

// Least-squares us = fixed + perItem * items over the points of one worker
// count. False with fewer than two different item counts.
static inline bool VK_RecordBench_FitLine( const std::vector<vkRecordBenchPoint_t> &points, int workers,
		double &fixed, double &perItem ) {
	double n = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
	for ( const vkRecordBenchPoint_t &p : points ) {
		if ( p.workers != workers ) {
			continue;
		}
		const double x = static_cast<double>( p.items );
		n += 1.0;
		sx += x;
		sy += p.us;
		sxx += x * x;
		sxy += x * p.us;
	}
	const double denominator = n * sxx - sx * sx;
	if ( n < 2.0 || denominator <= 0.0 ) {
		return false;
	}
	perItem = ( n * sxy - sx * sy ) / denominator;
	fixed = ( sy - perItem * sx ) / n;
	return true;
}

// The item count from which `workers` command buffers beat one, given what the
// engine pays on top of recording to use them (extraUs). 0 when they always do,
// -1 when they never do or the points cannot tell.
static inline int VK_RecordBench_BreakEven( const std::vector<vkRecordBenchPoint_t> &points, int workers, double extraUs ) {
	double serialFixed = 0.0, serialPerItem = 0.0, fixed = 0.0, perItem = 0.0;
	if ( workers < 2 || !VK_RecordBench_FitLine( points, 1, serialFixed, serialPerItem )
			|| !VK_RecordBench_FitLine( points, workers, fixed, perItem ) ) {
		return -1;
	}
	const double gainPerItem = serialPerItem - perItem;
	const double extraFixed = fixed + extraUs - serialFixed;
	if ( gainPerItem <= 0.0 ) {
		return -1;
	}
	if ( extraFixed <= 0.0 ) {
		return 0;
	}
	const double items = extraFixed / gainPerItem;
	return items < 1.0e9 ? static_cast<int>( items ) + 1 : -1;
}

// The part of the work that does not get faster with workers, by Amdahl's law
// over every worker count measured at `items`. 0 is perfect scaling and 1 is
// none; above 1, more workers are slower than one. -1 without data.
static inline double VK_RecordBench_SerialFraction( const std::vector<vkRecordBenchPoint_t> &points, int items ) {
	double serialUs = 0.0;
	for ( const vkRecordBenchPoint_t &p : points ) {
		if ( p.items == items && p.workers == 1 ) {
			serialUs = p.us;
		}
	}
	if ( serialUs <= 0.0 ) {
		return -1.0;
	}
	double sxx = 0.0, sxy = 0.0;
	for ( const vkRecordBenchPoint_t &p : points ) {
		if ( p.items != items || p.workers < 2 ) {
			continue;
		}
		const double ideal = 1.0 / static_cast<double>( p.workers );
		const double x = 1.0 - ideal;
		sxx += x * x;
		sxy += x * ( p.us / serialUs - ideal );
	}
	return sxx <= 0.0 ? -1.0 : sxy > 0.0 ? sxy / sxx : 0.0;
}

#endif /* !__VULKAN_PARALLEL_RECORD_MATH_H__ */

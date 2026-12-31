#!/usr/bin/env python3
"""Execute the missing-texture queue (ImageDemandLoad.cpp) around doubles of the image system.

A draw that finds a texture missing must not load it itself during play, must
not lose the request, and must not read files where they cannot be read (#259).
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

SUPPORT = r'''
#undef NDEBUG
#include <cassert>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
typedef long long int64;
template<class T> static T Min( T a, T b ) { return a < b ? a : b; }
template<class T> static T Max( T a, T b ) { return a > b ? a : b; }
enum { CVAR_RENDERER = 1, CVAR_BOOL = 2, CVAR_INTEGER = 4 };
struct idCVar {
	int value;
	idCVar( const char *, const char *v, int, const char *, int = 0, int = 0 ) : value( atoi( v ) ) {}
	bool GetBool() const { return value != 0; }
	int GetInteger() const { return value; }
};
struct idStr {
	static int Icmpn( const char *a, const char *b, int n ) { return strncmp( a, b, n ); }
	static int Icmp( const char *a, const char *b ) { return strcmp( a, b ); }
};
template<class T> struct idList {
	std::vector<T> items;
	int Num() const { return (int)items.size(); }
	void Append( const T &item ) { items.push_back( item ); }
	T &operator[]( int i ) { return items[ i ]; }
};
static int now = 100000;
static int Sys_Milliseconds() { return now; }
static bool awaitsRestart = false, tableFull = false, onRenderThread = false, overlap = false;
static bool loadingScreen = false, screenshot = false, loadWorks = true;
static int warnings = 0, reads = 0, workerCount = 0;
static bool R_DisplayPresentationAwaitsRestart() { return awaitsRestart; }
static bool VK_Image_TableExhausted() { return tableFull; }
static bool R_RenderThread_OnRenderThread() { return onRenderThread; }
static bool R_RenderThread_FrontEndMayOverlap() { return overlap; }
static void R_RenderThread_Sync( const char * ) { assert( !onRenderThread ); }
static bool R_LoadingScreenActive() { return loadingScreen; }
static bool R_SubmittedTakingScreenshot() { return screenshot; }
static bool R_ImagePolicyOperationAllowed() { return true; }
enum { TD_DEFAULT, TD_FONT };
enum { CF_2D, CF_CAMERA };
struct imageDeclaredPolicy_t { int filter, repeat, usage, cube; };
struct imageDecodeJob_t {
	enum { QUEUED, DONE };
	std::atomic<int> state{ QUEUED };
	struct { size_t bytes = 1024; } tape;
};
struct idImage {
	const char *name = "textures/test";
	bool loaded = false, file = true, scratch = false, level = true;
	int usage = TD_DEFAULT, cube = CF_2D, retryMsec = 0, bytes = 1024;
	double costMsec = 0.0;
	bool decodable = false;
	int order = 0;
	mutable std::atomic<unsigned char> demand{ 0 };
	bool IsLoaded() const { return loaded; }
	bool IsFileBacked() const { return file; }
	bool IsScratchImage() const { return scratch; }
	bool IsLevelReferenced() const { return level; }
	bool UploadFailed() const { return false; }
	bool StoredReduced() const { return false; }
	int GetUsage() const { return usage; }
	imageDeclaredPolicy_t GetDeclaredPolicy() const { return { 0, 0, 0, cube }; }
	const char *GetName() const { return name; }
	bool DemandLoadDue( int t ) const { return t >= retryMsec; }
	void DeferDemandLoad( int until ) { retryMsec = until; }
	void ClearDemandLoadRetry() { retryMsec = 0; }
	std::atomic<unsigned char> &DemandClass() const { return demand; }
	int StorageSize() const { return loaded ? bytes : 0; }
	void PurgeImage() { loaded = false; }
	void ActuallyLoadImage( bool ) {
		static int sequence = 0;
		assert( !( onRenderThread && overlap ) );	// files belong to the main thread
		reads++;
		order = ++sequence;
		const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>( costMsec );
		while ( std::chrono::steady_clock::now() < until ) {}
		loaded = loadWorks;
	}
	bool ReloadOrDefer( std::shared_ptr<imageDecodeJob_t> &job ) {
		if ( !decodable ) { ActuallyLoadImage( false ); return false; }
		job = std::make_shared<imageDecodeJob_t>();
		return true;
	}
	bool PublishDecodeJob( const std::shared_ptr<imageDecodeJob_t> & ) { ActuallyLoadImage( false ); return true; }
};
static std::vector<std::shared_ptr<imageDecodeJob_t>> submitted;
int R_ImageDecodeWorkers_Count( void ) { return workerCount; }
bool R_ImageDecodeWorkers_Submit( const std::shared_ptr<imageDecodeJob_t> &job ) { submitted.push_back( job ); return true; }
static int stopped = 0;
void R_ImageDecodeWorkers_StopIfIdle( void ) { stopped++; }
struct viewDef_s { const void *viewEntitys; bool temporalCaptureFrame; };
typedef viewDef_s viewDef_t;
struct idCmdArgs { int Argc() const { return 1; } const char *Argv( int ) const { return ""; } };
enum { CMD_FL_RENDERER = 1, CMD_FL_CHEAT = 2 };
struct { void AddCommand( const char *, void ( * )( const idCmdArgs & ), int, const char * ) {} } cmdDouble, *cmdSystem = &cmdDouble;
struct {
	void Warning( const char *, ... ) { ++warnings; }
	void Printf( const char *, ... ) {}
	void DPrintf( const char *, ... ) {}
} commonDouble, *common = &commonDouble;
struct { bool IsOpenGLRunning() const { return true; } const void *primaryWorld = &now; } tr;
struct { const void *readDemo = nullptr; } sessionDouble, *session = &sessionDouble;
struct { idList<idImage *> images; } globalDouble, *globalImages = &globalDouble;
#define OPENQ4_RENDERER_VK_MODULE
'''

CASES = r'''
static int entities;
static const viewDef_t scene = { &entities, false };
static const viewDef_t menu = { nullptr, false };
static void Drain() { for ( int i = 0; i < 10000 && R_ImageDemand_Pending() > 0; i++ ) R_ImageDemand_Service(); }

static void OneRequestHoweverOftenAsked() {
	idImage wall;
	reads = 0;
	for ( int i = 0; i < 1000; i++ ) {
		assert( !R_ImageDemand_Resolve( &wall, &scene ) && R_ImageDemand_IsPending( &wall ) );
	}
	assert( reads == 0 && R_ImageDemand_Pending() == 1 );	// never inside the draw
	R_ImageDemand_Service();
	assert( reads == 1 && wall.loaded && !R_ImageDemand_IsPending( &wall ) && R_ImageDemand_Pending() == 0 );
	assert( R_ImageDemand_Resolve( &wall, &scene ) && reads == 1 );
	assert( !R_ImageDemand_Resolve( nullptr, &scene ) );
}

static void ManyThreadsAsk() {
	std::vector<idImage> images( 500 );
	std::vector<std::thread> threads;
	for ( int t = 0; t < 4; t++ ) threads.emplace_back( [&]() { for ( idImage &i : images ) R_ImageDemand_Request( &i, IMAGE_DEMAND_DRAWN ); } );
	for ( std::thread &t : threads ) t.join();
	assert( R_ImageDemand_Pending() == 500 );
	reads = 0;
	Drain();
	assert( reads == 500 );
	for ( const idImage &i : images ) assert( i.loaded );
}

// a stand-in will not do for these, or nothing is gained by one
static void LoadsAtOnceWhereAStandInWillNotDo() {
	const auto immediate = []( idImage &image, const viewDef_t *view ) {
		image.loaded = false;
		const int before = reads;
		const bool resident = R_ImageDemand_Resolve( &image, view );
		assert( resident == ( reads == before + 1 ) && R_ImageDemand_IsPending( &image ) == !resident );
		Drain();
		return resident;
	};
	idImage wall, font, sky, art, generated;
	font.usage = TD_FONT;
	sky.cube = CF_CAMERA;
	art.name = "gfx/guis/hud/health";
	generated.file = false;
	assert( !immediate( wall, &scene ) );
	assert( immediate( wall, &menu ) && immediate( wall, nullptr ) );
	assert( immediate( font, &scene ) && immediate( sky, &scene ) && immediate( art, &scene ) && immediate( generated, &scene ) );
	const viewDef_t capture = { &entities, true };
	assert( immediate( wall, &capture ) );
	screenshot = true; assert( immediate( wall, &scene ) ); screenshot = false;
	loadingScreen = true; assert( immediate( wall, &scene ) ); loadingScreen = false;
	sessionDouble.readDemo = &now; assert( immediate( wall, &scene ) ); sessionDouble.readDemo = nullptr;
	image_demandLoad.value = 0; assert( immediate( wall, &scene ) ); image_demandLoad.value = 1;
	// unless the files belong to another thread, which every one of them must respect
	onRenderThread = overlap = true;
	for ( idImage *image : { &wall, &font, &sky, &art } ) {
		image->loaded = false;
		const int before = reads;
		assert( !R_ImageDemand_Resolve( image, &menu ) && !R_ImageDemand_LoadNow( image ) && reads == before && R_ImageDemand_IsPending( image ) );
	}
	onRenderThread = overlap = false;
	Drain();
	assert( wall.loaded && font.loaded && sky.loaded && art.loaded );
	// a render target has nothing to load
	idImage target;
	target.scratch = true;
	reads = 0;
	assert( !R_ImageDemand_Resolve( &target, &scene ) && !R_ImageDemand_Resolve( &target, &menu ) );
	assert( reads == 0 && R_ImageDemand_Pending() == 0 );
}

static void StaysInsideTheFrameBudget() {
	std::vector<idImage> slow( 6 ), large( 6 );
	image_demandLoadFrameMsec.value = 4;
	for ( idImage &i : slow ) { i.costMsec = 3.0; R_ImageDemand_Request( &i, IMAGE_DEMAND_DRAWN ); }
	reads = 0;
	R_ImageDemand_Service();
	assert( reads >= 1 && reads <= 2 );
	Drain();
	assert( reads == 6 );
	image_demandLoadFrameMsec.value = 100;
	image_demandLoadFrameKB.value = 1024;
	for ( idImage &i : large ) { i.bytes = 900 * 1024; R_ImageDemand_Request( &i, IMAGE_DEMAND_DRAWN ); }
	reads = 0;
	R_ImageDemand_Service();
	assert( reads == 2 );
	// an image larger than the whole budget still gets its turn
	Drain();
	idImage huge, next;
	huge.bytes = 64 << 20;
	R_ImageDemand_Request( &huge, IMAGE_DEMAND_DRAWN );
	R_ImageDemand_Request( &next, IMAGE_DEMAND_DRAWN );
	R_ImageDemand_Service();
	assert( huge.loaded && !next.loaded );
	R_ImageDemand_Service();
	assert( next.loaded );
	// nobody plays behind a loading screen
	for ( idImage &i : large ) { i.loaded = false; R_ImageDemand_Request( &i, IMAGE_DEMAND_DRAWN ); }
	loadingScreen = true;
	R_ImageDemand_Service();
	assert( R_ImageDemand_Pending() == 0 );
	loadingScreen = false;
	image_demandLoadFrameKB.value = 32768;
}

// Drawn images first, but a steady supply of them must not hold the rest back for good.
static void DrawnFirstAndNobodyStarves() {
	image_demandLoadFrameKB.value = 256;
	idImage ray, drawn, raised;
	for ( idImage *i : { &ray, &drawn, &raised } ) i->bytes = 1 << 20;
	R_ImageDemand_Request( &ray, IMAGE_DEMAND_OFFSCREEN );
	R_ImageDemand_Request( &raised, IMAGE_DEMAND_OFFSCREEN );
	R_ImageDemand_Request( &drawn, IMAGE_DEMAND_DRAWN );
	R_ImageDemand_Request( &raised, IMAGE_DEMAND_DRAWN );
	R_ImageDemand_Request( &raised, IMAGE_DEMAND_OFFSCREEN );	// never lowered
	assert( R_ImageDemand_Pending() == 3 );
	Drain();
	assert( raised.order < drawn.order && drawn.order < ray.order );
	std::vector<idImage> stream( 400 );
	ray.loaded = false;
	R_ImageDemand_Request( &ray, IMAGE_DEMAND_OFFSCREEN );
	int services = 0;
	for ( ; !ray.loaded && services < 400; services++ ) {
		stream[ services ].bytes = 1 << 20;
		R_ImageDemand_Request( &stream[ services ], IMAGE_DEMAND_DRAWN );
		R_ImageDemand_Service();
	}
	assert( services > 30 && services < 100 );
	Drain();
	image_demandLoadFrameKB.value = 32768;
}

static void FailuresWaitAndComeBack() {
	idImage broken;
	loadWorks = false;
	reads = warnings = 0;
	R_ImageDemand_Request( &broken, IMAGE_DEMAND_DRAWN );
	R_ImageDemand_Service();
	assert( reads == 1 && warnings == 1 && !R_ImageDemand_IsPending( &broken ) );
	for ( int i = 0; i < 100; i++ ) {
		now += 16;
		assert( !R_ImageDemand_Resolve( &broken, &scene ) && !R_ImageDemand_Resolve( &broken, &menu ) );
		R_ImageDemand_Service();
	}
	assert( reads == 1 );
	loadWorks = true;
	now += 5000;
	assert( !R_ImageDemand_Resolve( &broken, &scene ) );
	R_ImageDemand_Service();
	assert( reads == 2 && broken.loaded );
	// a full image table is known without reading a file, and a freed slot ends it
	idImage waiting;
	tableFull = true;
	assert( !R_ImageDemand_Resolve( &waiting, &menu ) && !R_ImageDemand_Resolve( &waiting, &scene ) && R_ImageDemand_Pending() == 0 && reads == 2 );
	tableFull = false;
	assert( R_ImageDemand_Resolve( &waiting, &menu ) && reads == 3 );
}

// A device that waits for its restart reads nothing; the restart loads everything.
static void ABlockedDeviceReadsNothing() {
	idImage before, after;
	R_ImageDemand_Request( &before, IMAGE_DEMAND_DRAWN );
	awaitsRestart = true;
	reads = 0;
	assert( !R_ImageDemand_Resolve( &after, &menu ) && !R_ImageDemand_Resolve( &after, &scene ) );
	for ( int i = 0; i < 10; i++ ) R_ImageDemand_Service();
	assert( reads == 0 && R_ImageDemand_Pending() == 1 );
	globalDouble.images.items = { &before, nullptr, &after };
	R_ImageDemand_Clear();		// the restart purges every image
	awaitsRestart = false;
	R_ImageDemand_Service();
	assert( reads == 0 && R_ImageDemand_Pending() == 0 && !R_ImageDemand_IsPending( &before ) );
	// and nothing about the old device keeps them from being asked for again
	assert( !R_ImageDemand_Resolve( &before, &scene ) );
	R_ImageDemand_Service();
	assert( before.loaded );
	globalDouble.images.items.clear();
}

static void WorkersDecodeWithoutHoldingTheFrame() {
	workerCount = 2;
	std::vector<idImage> images( 10 );
	for ( idImage &i : images ) { i.decodable = true; R_ImageDemand_Request( &i, IMAGE_DEMAND_DRAWN ); }
	reads = 0;
	R_ImageDemand_Service();
	assert( reads == 0 && submitted.size() == 6 && R_ImageDemand_DecodesInFlight() == 6 && R_ImageDemand_Pending() == 10 );
	R_ImageDemand_Service();
	assert( submitted.size() == 6 );			// still decoding: nothing to do
	// asked again while it is being decoded, it is not queued twice
	assert( !R_ImageDemand_Resolve( &images[ 0 ], &scene ) && R_ImageDemand_Pending() == 10 );
	// one a capture loads meanwhile is not loaded a second time
	assert( R_ImageDemand_Resolve( &images[ 1 ], &menu ) && reads == 1 );
	for ( int i = 0; i < 100 && R_ImageDemand_Pending() > 0; i++ ) {
		for ( const auto &job : submitted ) job->state = imageDecodeJob_t::DONE;
		R_ImageDemand_Service();
	}
	assert( reads == 10 );
	for ( const idImage &i : images ) assert( i.loaded );
	// a level change drops what is being decoded
	idImage old;
	old.decodable = true;
	globalDouble.images.items = { &old };
	R_ImageDemand_Request( &old, IMAGE_DEMAND_DRAWN );
	R_ImageDemand_Service();
	assert( R_ImageDemand_DecodesInFlight() == 1 );
	R_ImageDemand_Clear();
	assert( R_ImageDemand_Pending() == 0 && !R_ImageDemand_IsPending( &old ) && submitted.back().use_count() == 1 );
	stopped = 0;
	for ( int i = 0; i < 1000; i++ ) R_ImageDemand_Service();
	assert( stopped == 1 && reads == 10 );
	globalDouble.images.items.clear();
	workerCount = 0;
}

int main() {
	OneRequestHoweverOftenAsked();
	ManyThreadsAsk();
	LoadsAtOnceWhereAStandInWillNotDo();
	StaysInsideTheFrameBudget();
	DrawnFirstAndNobodyStarves();
	FailuresWaitAndComeBack();
	ABlockedDeviceReadsNothing();
	WorkersDecodeWithoutHoldingTheFrame();
	std::puts( "Missing textures: queued once, budgeted, ordered, retried, dropped with their device, loaded at once where a stand-in will not do" );
}
'''


def main() -> None:
    header = (ROOT / "src/renderer/ImageDemandLoad.h").read_text(encoding="utf-8")
    code = (ROOT / "src/renderer/ImageDemandLoad.cpp").read_text(encoding="utf-8")
    # the queue itself, without the engine headers the doubles stand in for
    code = re.sub(r'^#include .*$', "", code, flags=re.M)
    compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)
    if compiler is None:
        raise RuntimeError("a C++ compiler is required")
    scratch = ROOT / ".tmp/renderer-image-demand-load"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as directory:
        source, binary = Path(directory) / "queue.cpp", Path(directory) / "queue.exe"
        source.write_text("\n".join((SUPPORT, header, code, CASES)), encoding="utf-8")
        threads = [] if os.name == "nt" else ["-pthread"]
        subprocess.run([compiler, "-std=c++20", *threads, str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()

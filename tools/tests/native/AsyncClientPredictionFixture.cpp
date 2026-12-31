// Executes the production client prediction controller from src/framework/async/AsyncClient.cpp.
//
// tools/tests/mp_client_prediction_state.py splices the snapshot timing block - the resync
// and the clientPrediction/clientPredictTime adjustment - into SnapshotTiming() below.  The
// harness checks each step's direction, then closes the loop: a server and a client trade
// commands and snapshots over a fixed one-way delay, and the controller must bring the
// client's commands to the server ahead of the frame that uses them, with no resyncs once
// it has settled.  Before the fix a client behind its target was slammed to full slowdown
// and ended one frame behind the server with every command late.  A last loop stalls the
// client's frame again and again, as a hitch does, under delay and jitter: before the
// 13 November fix the catch-up climbed with each hitch to its clamp, and from then on every
// command the client sent reached the server late.
//
// The long-frame loops run the production PredictionMargin.h, the user command count per
// packet (AsyncClient_UsercmdsPerPacket) and the prediction cover as well. A client frame
// longer than about two tics holds back the commands that fell due during it; with the
// median target alone they reached the server after the frame that needed them, and a
// client below 30 fps did that on every frame. Long frames of a fixed length must leave no
// late command once the first has set the margin, a client at 30 or 20 fps none at all, and
// a realistic tail (random long frames of +20 to +60 ms, twice a second) a tenth of the late
// commands the target alone leaves. After one long frame, milder ones must not hold its
// margin. Smooth clients must get no margin at all, and neither must hitches the 100 ms
// clamp cut. A table of late commands per long frame against its
// length, with the margin and without it (net_clientPredictionMargin 0), measures the tail.
//
// The drawing loops put the picture on top: the production PresentationClock.h and
// PresentationSampleTime.h place each drawn frame between the two newest tics of a client
// this controller steers, at 60 to 240 frames a second. The same link runs once more as
// network games were before #315, with a tic every 16 or 17 ms, their old controller and
// their old clock rule. A body in steady motion must not be drawn less evenly than it was
// then.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#define ID_INLINE inline

// PRODUCTION_SIGN_MACRO

template<class T> T Min( T x, T y ) { return x < y ? x : y; }

namespace idMath {
inline int ClampInt( int min, int max, int value ) {
	return value < min ? min : ( value > max ? max : value );
}
}

// PRODUCTION_FAST_ADJUST
// PRODUCTION_EXCESS_SNAPSHOTS
// PRODUCTION_PACKET_COMMANDS

// PRODUCTION_PREDICTION_MARGIN

// PRODUCTION_PRESENTATION_CLOCK

// PRODUCTION_SAMPLE_TIME

static const int FRAME_MSEC = 16;
static const int MAX_PREDICTION_MSEC = 1000;
static const int FRAME_CLAMP_MSEC = 100;		// idAsyncClient::UpdateTime( CLIENT_FRAME_CLAMP_MSEC )
static const int USERCMD_BACKUP = 5;			// net_clientUsercmdBackup

static int AsyncClient_MaxPredictionMsec() {
	return MAX_PREDICTION_MSEC;
}

static struct {
	int GetUserCmdMSec() const { return FRAME_MSEC; }
} commonLocal, *common = &commonLocal;

static int AsyncClient_ConfiguredPredictionMsec() {
	return FRAME_MSEC;
}

// PRODUCTION_PREDICTION_COVER

// PRODUCTION_USERCMDS_PER_PACKET

struct ClientTiming {
	int gameFrame = 0;
	int gameTime = 0;
	int gameTimeResidual = 0;
	int clientPredictTime = 0;
	int clientPrediction = 0;
	int snapshotGameFrame = 0;
	int snapshotGameTime = 0;
	int clientTime = 0;
	int lastFrameMsec = 0;
	int reportedPrediction = 0;
	int predictionExcess = 0;
	idPredictionMargin predictionMargin;
};

// What idAsyncClient::RunFrame does with a frame of elapsed milliseconds before it reads the
// snapshots that came meanwhile: UpdateTime clamps it, and the margin sees it unless
// net_clientPredictionMargin is 0.
static int ClientFrame( ClientTiming &client, int elapsed, bool margin ) {
	const int msec = elapsed < FRAME_CLAMP_MSEC ? elapsed : FRAME_CLAMP_MSEC;
	client.clientTime += msec;
	if ( !margin ) {
		client.predictionMargin.Clear();
	} else {
		client.predictionMargin.Frame( client.clientTime, msec, FRAME_CLAMP_MSEC,
			AsyncClient_PredictionCoverMsec() );
	}
	client.gameTimeResidual += msec;
	client.lastFrameMsec = msec;
	return msec;
}

// What idAsyncClient::ProcessConnectResponseMessage starts with.
static void Join( ClientTiming &client, int roundTripMsec ) {
	int &clientPredictTime = client.clientPredictTime;
	int &clientPrediction = client.clientPrediction;
	int &reportedPrediction = client.reportedPrediction;
	int &predictionExcess = client.predictionExcess;
	idPredictionMargin &predictionMargin = client.predictionMargin;

	// PRODUCTION_JOIN_TIMING
}

static const int NO_COMMAND = 32767;	// the report of a server that got none since the last snapshot

static bool SnapshotTiming( ClientTiming &client, int aheadOfServer, int commandSlack ) {
	int &gameFrame = client.gameFrame;
	int &gameTime = client.gameTime;
	int &gameTimeResidual = client.gameTimeResidual;
	int &clientPredictTime = client.clientPredictTime;
	int &clientPrediction = client.clientPrediction;
	int &snapshotGameTime = client.snapshotGameTime;
	idPredictionMargin &predictionMargin = client.predictionMargin;
	int &reportedPrediction = client.reportedPrediction;
	int &predictionExcess = client.predictionExcess;
	const int lastFrameMsec = client.lastFrameMsec;
	const int snapshotGameFrame = client.snapshotGameFrame;
	int delta = 0;
	(void)snapshotGameFrame;
	(void)delta;

	// PRODUCTION_SNAPSHOT_TIMING

	return predictionResynced;
}

static int failures = 0;

static void Expect( bool condition, const char *what ) {
	if ( !condition ) {
		std::printf( "FAILED: %s\n", what );
		failures++;
	}
}

// One snapshot read by a client that has predicted lead ms past it, after a frame of frameMsec.
// early is how early the server says this client's commands come, beyond the cover the
// controller keeps.
static ClientTiming Step( int lead, int prediction, int predictTime, int early, int frameMsec = 0 ) {
	ClientTiming client;
	client.lastFrameMsec = frameMsec;
	client.snapshotGameFrame = 1000;
	client.snapshotGameTime = 1000 * FRAME_MSEC;
	client.gameTime = client.snapshotGameTime + lead;
	client.gameFrame = client.gameTime / FRAME_MSEC;
	client.clientPrediction = prediction;
	client.clientPredictTime = predictTime;
	SnapshotTiming( client, early + PREDICTION_REPORT_COVER_MSEC, early + PREDICTION_REPORT_COVER_MSEC );
	return client;
}

static void CheckDirections() {
	// Behind its target (delta < 0): the catch-up grows so more frames are predicted.
	ClientTiming behind = Step( 16, 60, 0, 0 );
	Expect( behind.clientPrediction == 61, "late commands raise the target by one" );
	Expect( behind.clientPredictTime > 0 && behind.clientPredictTime < 20,
		"a client behind its target speeds up by a bounded step" );

	// A small shortfall moves the catch-up by the one-unit step alone.
	ClientTiming nudge = Step( 16, 18, 0, 40 );
	Expect( nudge.clientPrediction == 17, "early commands lower the target by one" );
	Expect( nudge.clientPredictTime == 1, "a one-millisecond shortfall still speeds up" );

	// Ahead of its target (delta > 0): the catch-up shrinks.
	ClientTiming ahead = Step( 160, 40, 0, 40 );
	Expect( ahead.clientPrediction == 39, "early commands lower the target" );
	Expect( ahead.clientPredictTime < 0 && ahead.clientPredictTime > -40,
		"a client ahead of its target slows down by a bounded step" );

	// Exactly on target: nothing moves.
	ClientTiming exact = Step( 39, 40, 0, 40 );
	Expect( exact.clientPredictTime == 0, "on target, the catch-up stands" );

	// What has passed of the next tic counts: 32 ms of whole tics and 7 ms more are 39.
	ClientTiming fraction = Step( 32, 40, 7, 40 );
	Expect( fraction.clientPredictTime == 7, "the part of a tic that has passed counts" );

	// The snapshot waited up to a frame to be read. A lead that wait explains is no error, and
	// only what lies beyond it is steered away.
	ClientTiming waited = Step( 55, 40, 0, 40, 16 );
	Expect( waited.clientPredictTime == 0, "a lead the last frame explains is left alone" );
	ClientTiming beyond = Step( 59, 40, 0, 40, 16 );
	Expect( beyond.clientPredictTime == -2, "a lead beyond the last frame is steered away" );
	ClientTiming short_ = Step( 38, 40, 0, 40, 16 );
	Expect( short_.clientPredictTime == 1, "a frame's wait excuses no client behind its target" );

	// The exact report steers the target; with no command since the last snapshot, the next one
	// is at most a tic behind the newest, so it misses the target by what the newest lacks of
	// the cover. A dedicated server counts whole tics here: none ahead raises the target.
	ClientTiming silent;
	silent.clientPrediction = 40;
	SnapshotTiming( silent, PREDICTION_REPORT_COVER_MSEC - 1, NO_COMMAND );
	Expect( silent.clientPrediction == 41, "no command for a while raises the target" );
	ClientTiming none;
	none.clientPrediction = 40;
	SnapshotTiming( none, 0, NO_COMMAND );
	Expect( none.clientPrediction == 41, "no command for a while and none ahead raises the target" );
	ClientTiming enough;
	enough.clientPrediction = 40;
	SnapshotTiming( enough, PREDICTION_REPORT_COVER_MSEC, NO_COMMAND );
	Expect( enough.clientPrediction == 39, "no command for a while, but enough ahead, lowers the target" );
	ClientTiming whole;
	whole.clientPrediction = 40;
	SnapshotTiming( whole, 2 * FRAME_MSEC, PREDICTION_REPORT_COVER_MSEC + FRAME_MSEC - 1 );
	Expect( whole.clientPrediction == 41, "the least a command came early counts, not the whole tics" );

	// A snapshot newer than the client's predicted time, or one the client has run more than the
	// maximum past, puts the client back on the snapshot's frame.
	ClientTiming late = Step( -64, 60, 0, -80 );
	Expect( late.gameFrame == 1000 && late.gameTime == 1000 * FRAME_MSEC, "a client behind the snapshot resyncs to it" );
	ClientTiming runaway = Step( MAX_PREDICTION_MSEC + 16, 60, 0, 900 );
	Expect( runaway.gameFrame == 1000 && runaway.gameTime == 1000 * FRAME_MSEC,
		"a client past the maximum prediction resyncs to the snapshot" );

	// The clamps hold at both ends.
	ClientTiming far = Step( 0, 1000, 998, 0 );
	Expect( far.clientPredictTime == 999, "the catch-up closes on the maximum" );
	far = Step( 0, 1000, MAX_PREDICTION_MSEC, 0 );
	Expect( far.clientPredictTime == MAX_PREDICTION_MSEC, "and stops there" );
	ClientTiming early = Step( 990, 16, -990, 900 );
	Expect( early.clientPredictTime == -990 + 4 + 1, "whole tics far ahead of time not yet due are no lead" );
}

struct Packet {
	int arrival;
	int frame;
	int time;
	int ahead;
	int sequence = 0;
	int slack = 0;
};

// How early the server has the newest command: serverClient_t::clientAheadTime and commandSlack.
static int AheadOfServer( int commandFrame, int serverFrame, int serverResidual ) {
	return commandFrame * FRAME_MSEC - serverFrame * FRAME_MSEC - serverResidual;
}

// A server running 16 ms frames, sending a snapshot every other frame, and a client presenting
// every 16 ms, both seeing the other through a fixed one-way delay.
static void CheckClosedLoop( int oneWayMsec, int seconds ) {
	ClientTiming client;
	Join( client, 2 * oneWayMsec );
	int serverFrame = 0;
	int serverResidual = 0;
	int lastCommandFrame = -1;
	int commandSlack = NO_COMMAND;
	std::vector<Packet> toServer;
	std::vector<Packet> toClient;
	int lateCommands = 0;
	int settledSnapshots = 0;
	int settledResyncs = 0;
	int settledLate = 0;
	const int settleMsec = 5000;

	for ( int now = 0; now < seconds * 1000; now++ ) {
		// server
		for ( size_t i = 0; i < toServer.size(); ) {
			if ( toServer[i].arrival <= now ) {
				if ( toServer[i].frame > lastCommandFrame ) {
					lastCommandFrame = toServer[i].frame;
				}
				commandSlack = Min( commandSlack, AheadOfServer( lastCommandFrame, serverFrame, serverResidual ) );
				toServer.erase( toServer.begin() + i );
			} else {
				i++;
			}
		}
		if ( ++serverResidual >= FRAME_MSEC ) {
			serverResidual -= FRAME_MSEC;
			if ( lastCommandFrame < serverFrame ) {
				lateCommands++;		// the server would duplicate this client's last command
				if ( now >= settleMsec ) {
					settledLate++;
				}
			}
			serverFrame++;
			if ( ( serverFrame & 1 ) == 0 ) {
				const int ahead = AheadOfServer( lastCommandFrame, serverFrame, serverResidual );
				toClient.push_back( { now + oneWayMsec, serverFrame, serverFrame * FRAME_MSEC, ahead, 0, commandSlack } );
				commandSlack = NO_COMMAND;
			}
		}

		// client, once per presented frame
		if ( now % FRAME_MSEC != 0 ) {
			continue;
		}
		ClientFrame( client, FRAME_MSEC, true );
		for ( size_t i = 0; i < toClient.size(); ) {
			if ( toClient[i].arrival <= now ) {
				client.snapshotGameFrame = toClient[i].frame;
				client.snapshotGameTime = toClient[i].time;
				const bool resynced = SnapshotTiming( client, toClient[i].ahead, toClient[i].slack );
				if ( now >= settleMsec ) {
					settledSnapshots++;
					settledResyncs += resynced ? 1 : 0;
				}
				toClient.erase( toClient.begin() + i );
			} else {
				i++;
			}
		}
		while ( client.gameTimeResidual + client.clientPredictTime >= FRAME_MSEC ) {
			toServer.push_back( { now + oneWayMsec, client.gameFrame, client.gameTime, 0 } );
			client.gameFrame++;
			client.gameTime = client.gameFrame * FRAME_MSEC;
			client.gameTimeResidual -= FRAME_MSEC;
		}
	}

	char what[160];
	std::snprintf( what, sizeof( what ), "%d ms each way: settled snapshots arrive (%d)", oneWayMsec, settledSnapshots );
	Expect( settledSnapshots > 0, what );
	std::snprintf( what, sizeof( what ), "%d ms each way: no resync once settled (%d of %d)", oneWayMsec,
		settledResyncs, settledSnapshots );
	Expect( settledResyncs == 0, what );
	std::snprintf( what, sizeof( what ), "%d ms each way: commands reach the server in time once settled (%d late frames)",
		oneWayMsec, settledLate );
	Expect( settledLate == 0, what );
	std::snprintf( what, sizeof( what ), "%d ms each way: the target stays near the round trip (%d)", oneWayMsec,
		client.clientPrediction );
	Expect( client.clientPrediction <= 2 * oneWayMsec + 4 * FRAME_MSEC, what );
	std::snprintf( what, sizeof( what ), "%d ms each way: frames of one tic raise no margin (%d)", oneWayMsec,
		client.predictionMargin.PeakMsec() );
	Expect( client.predictionMargin.PeakMsec() == 0, what );
	std::printf( "loop %3d ms: target %d, catch-up %d, late frames %d (settled %d), resyncs %d of %d\n", oneWayMsec,
		client.clientPrediction, client.clientPredictTime, lateCommands, settledLate, settledResyncs, settledSnapshots );
}

// Hitches: the client's frame stalls stallMsec, every second, stalls times, once it has settled.
// idAsyncClient::UpdateTime( 100 ) gives a stalled frame 100 ms of it, and the snapshots that
// queued meanwhile are read in one go before the frame predicts. Packets take oneWayMsec plus
// up to jitterMsec, so snapshots reorder and the channel drops the ones older than the last it
// took. The server uses the command for each frame, if one has come, and reports how early the
// newest packet's last command arrived. During a stall commands are necessarily late; a few
// seconds after the last one the client must send them in time again. Before the fix each hitch
// over 100 ms left the catch-up that much higher, the clamp held it at the maximum, and every
// command the client sent from then on reached the server late.
static void CheckHitches( int oneWayMsec, int jitterMsec, int stallMsec, int stalls ) {
	ClientTiming client;
	Join( client, 2 * oneWayMsec );
	unsigned int random = 40708;
	auto jitter = [&]() {
		random = random * 1103515245u + 12345u;
		return jitterMsec ? static_cast<int>( ( random >> 16 ) % static_cast<unsigned int>( jitterMsec + 1 ) ) : 0;
	};
	int serverFrame = 0;
	int serverResidual = 0;
	int lastPacketFrame = -1;
	int commandSlack = NO_COMMAND;
	int snapshotSequence = 0;
	int lastSequence = -1;
	std::vector<int> received;	// the newest command frame the server has for each frame
	std::vector<Packet> toServer;
	std::vector<Packet> toClient;
	const int firstStall = 6000;
	const int recovered = firstStall + ( stalls - 1 ) * 1000 + stallMsec + 4000;
	const int end = recovered + 10000;
	int stalledUntil = -1;
	int lastPresent = 0;
	int lateAfterRecovery = 0;
	int highestCatchUp = 0;
	int highestMargin = 0;

	for ( int now = 0; now < end; now++ ) {
		for ( size_t i = 0; i < toServer.size(); ) {
			if ( toServer[i].arrival <= now ) {
				if ( static_cast<int>( received.size() ) <= toServer[i].frame ) {
					received.resize( toServer[i].frame + 1, 0 );
				}
				received[ toServer[i].frame ] = 1;
				lastPacketFrame = toServer[i].frame;
				commandSlack = Min( commandSlack, AheadOfServer( lastPacketFrame, serverFrame, serverResidual ) );
				toServer.erase( toServer.begin() + i );
			} else {
				i++;
			}
		}
		if ( ++serverResidual >= FRAME_MSEC ) {
			serverResidual -= FRAME_MSEC;
			const bool have = serverFrame < static_cast<int>( received.size() ) && received[ serverFrame ];
			if ( !have && now >= recovered ) {
				lateAfterRecovery++;
			}
			serverFrame++;
			if ( ( serverFrame & 1 ) == 0 ) {
				const int ahead = AheadOfServer( lastPacketFrame, serverFrame, serverResidual );
				toClient.push_back( { now + oneWayMsec + jitter(), serverFrame, serverFrame * FRAME_MSEC, ahead,
					snapshotSequence++, commandSlack } );
				commandSlack = NO_COMMAND;
			}
		}

		for ( int stall = 0; stall < stalls; stall++ ) {
			if ( now == firstStall + stall * 1000 ) {
				stalledUntil = now + stallMsec;
			}
		}
		if ( now < stalledUntil || now - lastPresent < FRAME_MSEC ) {
			continue;
		}
		const int elapsed = now - lastPresent;
		lastPresent = now;
		ClientFrame( client, elapsed, true );
		highestMargin = std::max( highestMargin, client.predictionMargin.PeakMsec() );
		std::vector<Packet> ready;
		for ( size_t i = 0; i < toClient.size(); ) {
			if ( toClient[i].arrival <= now ) {
				ready.push_back( toClient[i] );
				toClient.erase( toClient.begin() + i );
			} else {
				i++;
			}
		}
		for ( size_t a = 0; a < ready.size(); a++ ) {
			for ( size_t b = a + 1; b < ready.size(); b++ ) {
				if ( ready[b].arrival < ready[a].arrival ) {
					const Packet swap = ready[a];
					ready[a] = ready[b];
					ready[b] = swap;
				}
			}
		}
		for ( const Packet &packet : ready ) {
			if ( packet.sequence <= lastSequence ) {
				continue;
			}
			lastSequence = packet.sequence;
			client.snapshotGameFrame = packet.frame;
			client.snapshotGameTime = packet.time;
			SnapshotTiming( client, packet.ahead, packet.slack );
			if ( now >= recovered && client.clientPredictTime > highestCatchUp ) {
				highestCatchUp = client.clientPredictTime;
			}
		}
		while ( client.gameTimeResidual + client.clientPredictTime >= FRAME_MSEC ) {
			toServer.push_back( { now + oneWayMsec + jitter(), client.gameFrame, client.gameTime, 0, 0 } );
			client.gameFrame++;
			client.gameTime = client.gameFrame * FRAME_MSEC;
			client.gameTimeResidual -= FRAME_MSEC;
		}
	}

	char what[200];
	std::snprintf( what, sizeof( what ), "%d ms +-%d, %d hitches of %d ms: commands reach the server in time again (%d late frames)",
		oneWayMsec, jitterMsec, stalls, stallMsec, lateAfterRecovery );
	Expect( lateAfterRecovery == 0, what );
	std::snprintf( what, sizeof( what ), "%d ms +-%d, %d hitches of %d ms: the catch-up stays off its clamp (%d)",
		oneWayMsec, jitterMsec, stalls, stallMsec, highestCatchUp );
	Expect( highestCatchUp < MAX_PREDICTION_MSEC, what );
	std::snprintf( what, sizeof( what ), "%d ms +-%d, %d hitches of %d ms: hitches the clamp cut raise no margin (%d)",
		oneWayMsec, jitterMsec, stalls, stallMsec, highestMargin );
	Expect( highestMargin == 0, what );
	std::printf( "hitches %3d ms +-%2d, %d x %d ms: target %d, catch-up %d (highest %d), late frames after recovery %d\n",
		oneWayMsec, jitterMsec, stalls, stallMsec, client.clientPrediction, client.clientPredictTime, highestCatchUp,
		lateAfterRecovery );
}

// A link with long client frames. The server runs 16 ms frames and sends a snapshot every
// other one; packets take oneWayMsec plus up to jitterMsec each way, so a burst reorders and
// the server's channel discards a packet older than the newest it has taken, as
// idMsgChannel::Process does. A packet carries AsyncClient_UsercmdsPerPacket commands up to
// its own frame. The server uses the command for each frame if one has come and otherwise
// repeats the last: that frame is late. The client presents frameMsec frames (one more or
// less at random); longFrame() gives the length of the next long frame, or 0 for an ordinary
// one. The commands that fell due during a frame are made after it, as RunFrame does.
struct LinkResult {
	int late = 0;				// frames the server ran on a repeated command after settling
	int lateAfterLearn = 0;		// of those, the ones after learnMsec past the first long frame
	int longFrames = 0;			// long frames after settling
	int firstLong = -1;
	double waitMsec = 0;		// how long a command waited at the server, on average
	int highestMargin = 0;
	double meanMargin = 0;
	int rises = 0;				// snapshots that moved the target forward by more than its step
	int finalMargin = 0;
};

struct Link {
	int oneWayMsec = 0;
	int jitterMsec = 0;
	int frameMsec = FRAME_MSEC;
	bool margin = true;
	int settleMsec = 8000;
	int seconds = 60;
	int learnMsec = 1000;
	unsigned int seed = 40708;
};

template<typename LongFrame>
static LinkResult RunLink( const Link &link, LongFrame longFrame ) {
	ClientTiming client;
	Join( client, 2 * link.oneWayMsec );
	unsigned int random = link.seed;
	auto next = [&]() {
		random = random * 1103515245u + 12345u;
		return random >> 8;
	};
	auto jitter = [&]() {
		return link.jitterMsec ? static_cast<int>( next() % static_cast<unsigned int>( link.jitterMsec + 1 ) ) : 0;
	};
	struct Datagram {
		int arrival;
		int sequence;
		int frame;
		int count;
		int ahead;
		int slack;
	};
	int commandSlack = NO_COMMAND;
	std::vector<Datagram> toServer;
	std::vector<Datagram> toClient;
	std::vector<int> received;		// arrival time of each frame's command, -1 for none yet
	int serverFrame = 0;
	int serverResidual = 0;
	int lastPacketFrame = -1;
	int lastPacketSequence = -1;
	int sendSequence = 0;
	int snapshotSequence = 0;
	int lastSnapshotSequence = -1;
	int nextPresent = 0;
	int lastPresent = 0;
	const int end = link.settleMsec + link.seconds * 1000;
	LinkResult result;
	double waitSum = 0;
	int waitCount = 0;
	double marginSum = 0;
	int marginCount = 0;
	auto byArrival = []( const Datagram &a, const Datagram &b ) { return a.arrival < b.arrival; };

	for ( int now = 0; now < end; now++ ) {
		std::stable_sort( toServer.begin(), toServer.end(), byArrival );
		while ( !toServer.empty() && toServer.front().arrival <= now ) {
			const Datagram datagram = toServer.front();
			toServer.erase( toServer.begin() );
			if ( datagram.sequence <= lastPacketSequence ) {
				continue;	// out of order: the channel discards it
			}
			lastPacketSequence = datagram.sequence;
			lastPacketFrame = datagram.frame;
			commandSlack = Min( commandSlack, AheadOfServer( lastPacketFrame, serverFrame, serverResidual ) );
			if ( static_cast<int>( received.size() ) <= datagram.frame ) {
				received.resize( datagram.frame + 1, -1 );
			}
			for ( int frame = std::max( 0, datagram.frame - datagram.count + 1 ); frame <= datagram.frame; frame++ ) {
				if ( received[frame] < 0 ) {
					received[frame] = now;
				}
			}
		}
		if ( ++serverResidual >= FRAME_MSEC ) {
			serverResidual -= FRAME_MSEC;
			const int arrived = serverFrame < static_cast<int>( received.size() ) ? received[serverFrame] : -1;
			if ( now >= link.settleMsec ) {
				if ( arrived < 0 ) {
					result.late++;
					if ( result.firstLong >= 0 && now >= result.firstLong + link.learnMsec ) {
						result.lateAfterLearn++;
					}
				} else {
					waitSum += now - arrived;
					waitCount++;
				}
			}
			serverFrame++;
			if ( ( serverFrame & 1 ) == 0 ) {
				const int ahead = AheadOfServer( lastPacketFrame, serverFrame, serverResidual );
				toClient.push_back( { now + link.oneWayMsec + jitter(), snapshotSequence++, serverFrame, 0, ahead, commandSlack } );
				commandSlack = NO_COMMAND;
			}
		}

		if ( now < nextPresent ) {
			continue;
		}
		const int elapsed = now - lastPresent;
		lastPresent = now;
		int frame = link.frameMsec + static_cast<int>( next() % 3u ) - 1;
		if ( now >= link.settleMsec ) {
			const int longMsec = longFrame( now, next );
			if ( longMsec > 0 ) {
				frame = longMsec;
				result.longFrames++;
				if ( result.firstLong < 0 ) {
					result.firstLong = now;
				}
			}
		}
		nextPresent = now + frame;

		ClientFrame( client, elapsed, link.margin );
		std::stable_sort( toClient.begin(), toClient.end(), byArrival );
		while ( !toClient.empty() && toClient.front().arrival <= now ) {
			const Datagram snapshot = toClient.front();
			toClient.erase( toClient.begin() );
			if ( snapshot.sequence <= lastSnapshotSequence ) {
				continue;
			}
			lastSnapshotSequence = snapshot.sequence;
			client.snapshotGameFrame = snapshot.frame;
			client.snapshotGameTime = snapshot.frame * FRAME_MSEC;
			const int before = client.clientPrediction;
			SnapshotTiming( client, snapshot.ahead, snapshot.slack );
			if ( client.clientPrediction > before + 1 ) {
				result.rises++;
			}
		}
		int usercmdsSentThisFrame = 0;
		while ( client.gameTimeResidual + client.clientPredictTime >= FRAME_MSEC ) {
			const int count = AsyncClient_UsercmdsPerPacket( USERCMD_BACKUP, usercmdsSentThisFrame );
			usercmdsSentThisFrame++;
			toServer.push_back( { now + link.oneWayMsec + jitter(), sendSequence++, client.gameFrame, count, 0, 0 } );
			client.gameFrame++;
			client.gameTime = client.gameFrame * FRAME_MSEC;
			client.gameTimeResidual -= FRAME_MSEC;
		}
		if ( now >= link.settleMsec ) {
			const int margin = client.predictionMargin.Margin( AsyncClient_PredictionCoverMsec() );
			result.highestMargin = std::max( result.highestMargin, margin );
			result.finalMargin = margin;
			marginSum += margin;
			marginCount++;
		}
	}
	result.waitMsec = waitCount ? waitSum / waitCount : 0.0;
	result.meanMargin = marginCount ? marginSum / marginCount : 0.0;
	return result;
}

// A long frame of longMsec every one to three seconds.
static auto EveryFewSeconds( int longMsec ) {
	int due = -1;
	return [longMsec, due]( int now, auto &next ) mutable {
		if ( due < 0 ) {
			due = now + 1000 + static_cast<int>( next() % 2001u );
		}
		if ( now < due ) {
			return 0;
		}
		due = now + 1000 + static_cast<int>( next() % 2001u );
		return longMsec;
	};
}

// Long frames of +minExtra to +maxExtra ms over a 16 ms frame, perSecond of them a second on
// average (exponential spacing).
static auto RandomTail( double perSecond, int minExtra, int maxExtra ) {
	int due = -1;
	return [perSecond, minExtra, maxExtra, due]( int now, auto &next ) mutable {
		auto spacing = [&]() {
			const double uniform = ( static_cast<double>( next() % 1000000u ) + 0.5 ) / 1000000.0;
			return static_cast<int>( -std::log( uniform ) / perSecond * 1000.0 );
		};
		if ( due < 0 ) {
			due = now + spacing();
		}
		if ( now < due ) {
			return 0;
		}
		due = now + spacing();
		return FRAME_MSEC + minExtra + static_cast<int>( next() % static_cast<unsigned int>( maxExtra - minExtra + 1 ) );
	};
}

static auto NoLongFrames() {
	return []( int, auto & ) { return 0; };
}

// One 96 ms frame, as a join or a level's first fight can make, then 40 ms frames every
// one to three seconds.
static auto SpikeThenMild() {
	bool spiked = false;
	auto mild = EveryFewSeconds( 40 );
	return [spiked, mild]( int now, auto &next ) mutable {
		if ( !spiked ) {
			spiked = true;
			return 96;
		}
		return mild( now, next );
	};
}

static void CheckLongFrames() {
	char what[220];
	// Long frames of one length: once the first has set the margin, none may leave a late
	// command, over a clean link or 80 ms +-20 each way. The 96 ms frames make bursts of six
	// commands and more, which reorder on the jittery link.
	const int lengths[] = { 36, 56, 76, 96 };
	const int links[][2] = { { 0, 0 }, { 80, 20 } };
	for ( const auto &delay : links ) {
		for ( const int length : lengths ) {
			Link link;
			link.oneWayMsec = delay[0];
			link.jitterMsec = delay[1];
			const LinkResult result = RunLink( link, EveryFewSeconds( length ) );
			std::snprintf( what, sizeof( what ), "%d ms +-%d, %d ms frames every few seconds: no late command once the "
				"margin is set (%d late frames after the first, %d in all, margin %d)", delay[0], delay[1], length,
				result.lateAfterLearn, result.late, result.highestMargin );
			Expect( result.longFrames > 10 && result.lateAfterLearn == 0, what );
			// Frames of one length set the margin once and must not push the target forward
			// again and again.
			std::snprintf( what, sizeof( what ), "%d ms +-%d, %d ms frames every few seconds: the target jumps only "
				"when the margin first grows (%d jumps)", delay[0], delay[1], length, result.rises );
			Expect( result.rises <= 2, what );
			std::printf( "long frames %3d ms +-%2d, %2d ms: %d long, late %d (after the first %d), margin %d, wait %.1f ms, "
				"%d jumps\n", delay[0], delay[1], length, result.longFrames, result.late, result.lateAfterLearn,
				result.highestMargin, result.waitMsec, result.rises );
		}
	}

	// A client below 32 fps makes commands late with the target alone. At 10 fps every frame
	// is a burst of six or seven, which the jittery link reorders.
	const int slowFrames[] = { 33, 50, 98 };
	for ( const auto &delay : links ) {
		for ( const int frameMsec : slowFrames ) {
			Link link;
			link.oneWayMsec = delay[0];
			link.jitterMsec = delay[1];
			link.frameMsec = frameMsec;
			const LinkResult result = RunLink( link, NoLongFrames() );
			std::snprintf( what, sizeof( what ), "%d ms +-%d, steady %d ms frames: commands reach the server in time "
				"(%d late frames, margin %d)", delay[0], delay[1], frameMsec, result.late, result.highestMargin );
			Expect( result.late == 0, what );
			std::printf( "steady %3d ms +-%2d, %d ms frames: late %d, margin %d, wait %.1f ms\n", delay[0], delay[1],
				frameMsec, result.late, result.highestMargin, result.waitMsec );
		}
	}

	// Smooth clients pay nothing: no margin, and commands wait no longer than with the target alone.
	const int smoothFrames[] = { 16, 7 };
	for ( const auto &delay : links ) {
		for ( const int frameMsec : smoothFrames ) {
			Link link;
			link.oneWayMsec = delay[0];
			link.jitterMsec = delay[1];
			link.frameMsec = frameMsec;
			const LinkResult with = RunLink( link, NoLongFrames() );
			link.margin = false;
			const LinkResult without = RunLink( link, NoLongFrames() );
			std::snprintf( what, sizeof( what ), "%d ms +-%d, smooth %d ms frames: no margin and no extra wait (margin %d, "
				"wait %.1f against %.1f ms)", delay[0], delay[1], frameMsec, with.highestMargin, with.waitMsec, without.waitMsec );
			Expect( with.highestMargin == 0 && with.waitMsec <= without.waitMsec + 0.5, what );
		}
	}

	// One long frame must not hold its margin while milder long frames keep coming: they
	// keep only their own. Once the 96 ms frame has decayed (10 s held, then 1 ms per
	// 250 ms), the margin covers the 40 ms frames and no more: their length beyond the cover
	// and a 24th (PredictionMargin.h).
	const int mildMargin = ( ( 40 - AsyncClient_PredictionCoverMsec() ) * 25 + 23 ) / 24;
	for ( const auto &delay : links ) {
		Link link;
		link.oneWayMsec = delay[0];
		link.jitterMsec = delay[1];
		const LinkResult result = RunLink( link, SpikeThenMild() );
		std::snprintf( what, sizeof( what ), "%d ms +-%d, one 96 ms frame then 40 ms frames: the margin falls back to what "
			"the 40 ms frames need (%d, highest %d) and they stay on time (%d late after the first)", delay[0], delay[1],
			result.finalMargin, result.highestMargin, result.lateAfterLearn );
		Expect( result.highestMargin >= 60 && result.finalMargin > 0 && result.finalMargin <= mildMargin &&
			result.lateAfterLearn == 0, what );
		std::printf( "spike then mild %3d ms +-%2d: margin %d at first, %d at the end, late %d (after the first %d), "
			"wait %.1f ms\n", delay[0], delay[1], result.highestMargin, result.finalMargin, result.late,
			result.lateAfterLearn, result.waitMsec );
	}

	// A realistic tail: long frames of +20 to +60 ms, twice a second on average, over two
	// minutes. With the margin, at most a tenth of the late commands the target alone leaves.
	for ( const auto &delay : links ) {
		Link link;
		link.oneWayMsec = delay[0];
		link.jitterMsec = delay[1];
		link.seconds = 120;
		const LinkResult with = RunLink( link, RandomTail( 0.5, 20, 60 ) );
		link.margin = false;
		const LinkResult without = RunLink( link, RandomTail( 0.5, 20, 60 ) );
		std::snprintf( what, sizeof( what ), "%d ms +-%d, random long frames of +20 to +60 ms: the margin keeps nine in ten "
			"late commands on time (%d late against %d)", delay[0], delay[1], with.late, without.late );
		Expect( without.late > 0 && with.late * 10 <= without.late, what );
		std::printf( "random tail %3d ms +-%2d: late %d with the margin (mean %.1f ms, wait %.1f ms), %d without "
			"(wait %.1f ms), %d long frames\n", delay[0], delay[1], with.late, with.meanMargin, with.waitMsec,
			without.late, without.waitMsec, with.longFrames );
	}
}

// The measurement: late commands per long frame against its length, one long frame every one
// to three seconds over 80 ms +-20, with the margin and without it. Printed only.
static void MeasureTail() {
	std::printf( "late commands per long frame, 80 ms +-20, against frame length (target alone / with margin, "
		"mean wait at the server):\n" );
	const int lengths[] = { 21, 26, 31, 36, 41, 46, 56, 66, 76, 86, 96 };
	for ( const int length : lengths ) {
		Link link;
		link.oneWayMsec = 80;
		link.jitterMsec = 20;
		link.margin = false;
		const LinkResult without = RunLink( link, EveryFewSeconds( length ) );
		link.margin = true;
		const LinkResult with = RunLink( link, EveryFewSeconds( length ) );
		std::printf( "  %2d ms (+%2d): %.2f / %.2f   wait %5.1f / %5.1f ms\n", length, length - FRAME_MSEC,
			without.longFrames ? static_cast<double>( without.late ) / without.longFrames : 0.0,
			with.longFrames ? static_cast<double>( with.late ) / with.longFrames : 0.0, without.waitMsec, with.waitMsec );
	}
}

// Network games as they were before #315, kept for the comparison. Their game frames took
// 1000/60 ms for 16 ms of game time, on a ladder of 16, 17 and 17 ms.
static int FrameMsecBefore( int gameFrame ) {
	return ( gameFrame + 1 ) * 1000 / 60 - gameFrame * 1000 / 60;
}

// The controller steered by whole tics: the server's report, and gameTime against the
// snapshot's. The default target stood for the next frame's 16 or 17 ms.
struct ControllerBefore {
	int appliedPeak = 0;

	static int TargetMsec( const ClientTiming &client ) {
		return FrameMsecBefore( client.gameFrame + 1 );
	}

	static void Frame( ClientTiming &client, int elapsed ) {
		const int msec = elapsed < FRAME_CLAMP_MSEC ? elapsed : FRAME_CLAMP_MSEC;
		client.clientTime += msec;
		client.predictionMargin.Frame( client.clientTime, msec, FRAME_CLAMP_MSEC, 2 * TargetMsec( client ) );
		client.gameTimeResidual += msec;
	}

	bool Snapshot( ClientTiming &client, int aheadOfServer ) {
		const bool resynced = client.gameTime < client.snapshotGameTime ||
			client.gameTime > client.snapshotGameTime + MAX_PREDICTION_MSEC;
		if ( resynced ) {
			client.gameFrame = client.snapshotGameFrame;
			client.gameTime = client.snapshotGameTime;
		}
		const int target = TargetMsec( client );
		const int cover = 2 * target;
		const int peak = client.predictionMargin.PeakMsec();
		const int margin = std::max( 0, peak - cover );
		client.clientPrediction += std::max( 0, margin - std::max( 0, appliedPeak - cover ) );
		appliedPeak = peak;
		client.clientPrediction += aheadOfServer < target + margin ? 1 : -1;
		client.clientPrediction = idMath::ClampInt( target, MAX_PREDICTION_MSEC, client.clientPrediction );
		const int delta = client.gameTime - ( client.snapshotGameTime + client.clientPrediction );
		const int caughtUp = client.clientPredictTime + client.gameTimeResidual - delta / PREDICTION_FAST_ADJUST - ( delta < 0 ? -1 : 1 );
		client.clientPredictTime = idMath::ClampInt( -MAX_PREDICTION_MSEC, MAX_PREDICTION_MSEC,
			resynced ? client.clientPrediction : caughtUp );
		client.gameTimeResidual = 0;
		return resynced;
	}
};

// Every request taught the clock, the one inside a tic as well, and up to 1 ms of any lag was
// made up on every tic.
struct ClockBefore {
	bool valid = false;
	int anchorGame = 0;
	double anchorReal = 0.0;
	double lastObserved = 0.0;

	double Phase( int gameTime, double now ) {
		const double period = 1000.0 / 60.0;
		const int delta = gameTime - anchorGame;
		if ( !valid || delta < 0 || delta > FRAME_MSEC * 4 || now < lastObserved ||
			( delta > 0 && now - anchorReal > period * 4.0 ) ) {
			anchorReal = now;
			valid = true;
		} else if ( delta > 0 ) {
			anchorReal += static_cast<double>( delta ) / FRAME_MSEC * period;
			anchorReal += std::min( now - anchorReal, 1.0 );
		}
		anchorGame = gameTime;
		lastObserved = now;
		return std::max( 0.0, std::min( 1.0, ( now - anchorReal ) / period ) );
	}
};

// How a frame reaches the screen, as in PresentationClockTest.cpp: the limiter spaces the
// frames, or V-Sync does, waited for in the swap or by the first draw call after it.
enum pacing_t { PACING_CAP, PACING_SWAP, PACING_DRAW };

struct Picture {
	double hz = 60.0;
	pacing_t pacing = PACING_SWAP;
	bool host = false;			// a listen host, which runs its own tics
	int oneWayMsec = 0;
	int jitterMsec = 0;
	double longPerSecond = 0.0;	// long frames of +20 to +60 ms
	int stallMsec = 0;			// and one of these every five seconds
	bool join = false;			// the server has run for a while, and the client waits for its first snapshot
	unsigned int seed = 40708;
	int seconds = 60;
};

// The body's drawn places against the time its frames were shown, in game ms: how far each
// step and each place is off steady motion (rms). own is the player's view, drawn between
// tics; other a remote player, drawn at whole ones.
struct Evenness {
	double step = 0.0;
	double place = 0.0;
	double other = 0.0;
	double doubles = 0.0;		// remote players' steps of two tics or more, a second
	int late = 0;				// commands the server did without after settling
	int resyncs = 0;
	int back = 0;				// steps backwards of the own view
	double waitMsec = 0.0;		// how long a command waited at the server, on average
	double pace = 0.0;			// game ms a real second
	// What the server is told a command's client predicts, less the age the snapshot it aimed
	// at really had. A shot is rewound by the one (idGameLocal::EstimateMPLagCompensation)
	// where the other would be exact: the mean and the spread of the difference, in game ms.
	double rewind = 0.0;
	double rewindSpread = 0.0;
	// The five seconds after a join: commands the server did without, frames that resynced, steps
	// backwards and the longest jump of the own view (ms off the time between two pictures), and
	// for each of the first ten snapshots the rewind above, summed over the commands after it.
	static const int JOIN_MSEC = 5000;
	static const int JOIN_REPORTS = 10;
	int joinLate = 0;
	int joinResyncs = 0;
	int joinBack = 0;
	double joinJump = 0.0;
	double joinRewind[JOIN_REPORTS] = {};
	int joinCommands[JOIN_REPORTS] = {};
};

// The median over several runs, of the values a single long frame decides; the rest summed
// or worst.
static const unsigned int SEEDS[] = { 11, 23, 37, 41, 59, 67, 73, 89, 97 };

static Evenness Draw( const Picture &picture, bool before ) {
	ClientTiming client;
	ControllerBefore controllerBefore;
	if ( !picture.host ) {
		// The answer to the connect request is read by one of the client's frames, too.
		const double period = 1000.0 / picture.hz;
		const int roundTripMsec = !picture.join ? 2 * picture.oneWayMsec :
			static_cast<int>( std::max( 1.0, std::ceil( 2 * picture.oneWayMsec / period ) ) * period );
		if ( before ) {
			client.clientPrediction = client.clientPredictTime = roundTripMsec;
		} else {
			Join( client, roundTripMsec );
		}
	}
	// idAsyncClient::RunFrame runs no frame before the first snapshot, and that finds the
	// client on the frame the server named when it answered.
	bool waiting = picture.join;
	if ( picture.join ) {
		client.gameFrame = 900;
		client.gameTime = client.gameFrame * FRAME_MSEC;
	}
	int joinPictures = 0;
	int joinSnapshots = 0;
	double joinedAt = 0.0;
	unsigned int random = picture.seed;
	auto unit = [&]() {
		random = random * 1103515245u + 12345u;
		return static_cast<double>( ( random >> 8 ) % 1000000u ) / 1000000.0;
	};
	// The link has numbers of its own, so both see the same frames.
	unsigned int linkRandom = picture.seed ^ 0x5a5a5a5au;
	auto jitter = [&]() {
		linkRandom = linkRandom * 1103515245u + 12345u;
		return picture.jitterMsec ? static_cast<int>( ( linkRandom >> 8 ) % static_cast<unsigned int>( picture.jitterMsec + 1 ) ) : 0;
	};
	auto frameMsec = [&]( int gameFrame ) { return before ? FrameMsecBefore( gameFrame ) : FRAME_MSEC; };
	struct Datagram {
		int arrival;
		int sequence;
		int frame;
		int count;
		int ahead;
		int slack;
	};
	auto byArrival = []( const Datagram &a, const Datagram &b ) { return a.arrival < b.arrival; };
	std::vector<Datagram> toServer;
	std::vector<Datagram> toClient;
	std::vector<int> received;		// arrival time of each frame's command, -1 for none yet
	int serverFrame = picture.join ? 1000 : 0;
	int serverResidual = 0;
	int lastPacketFrame = -1;
	int lastPacketSequence = -1;
	int commandSlack = NO_COMMAND;
	int sendSequence = 0;
	int snapshotSequence = 0;
	int lastSnapshotSequence = -1;
	int serverNow = 0;
	const int settleMsec = 8000;
	const double interval = 1000.0 / picture.hz;
	const double end = settleMsec + picture.seconds * 1000.0;

	openq4::PresentationClock clock;
	openq4::PresentationSampleTime sample;
	ClockBefore clockBefore;
	Evenness result;
	double grid = FRAME_MSEC * unit();
	double ready = 0.0;
	int lastClientMsec = 0;
	int nextStall = settleMsec + 1000;
	double previousOwn = 0.0;
	int previousTime = 0;
	double previousShown = 0.0;
	const double rate = before ? FRAME_MSEC * 60.0 / 1000.0 : 1.0;
	std::vector<double> places;
	double firstOwn = 0.0;
	double firstShown = -1.0;
	double waited = 0.0;
	int waits = 0;
	int commands = 0;

	while ( grid < end ) {
		grid += interval;
		// A long frame: the next picture is as many refreshes late as it takes.
		if ( picture.longPerSecond > 0.0 && unit() < picture.longPerSecond * interval / 1000.0 ) {
			grid += std::ceil( ( 20.0 + 40.0 * unit() ) / interval ) * interval;
		}
		if ( picture.stallMsec && grid > nextStall ) {
			grid += std::ceil( picture.stallMsec / interval ) * interval;
			nextStall += 5000;
		}
		const double start = picture.pacing == PACING_CAP ? std::max( ready, grid ) + 0.02 * unit() : std::max( ready, grid );
		const int clientNow = static_cast<int>( start );

		// The link and the server up to now.
		for ( ; !picture.host && serverNow <= clientNow; serverNow++ ) {
			std::stable_sort( toServer.begin(), toServer.end(), byArrival );
			while ( !toServer.empty() && toServer.front().arrival <= serverNow ) {
				const Datagram datagram = toServer.front();
				toServer.erase( toServer.begin() );
				if ( datagram.sequence <= lastPacketSequence ) {
					continue;
				}
				lastPacketSequence = datagram.sequence;
				lastPacketFrame = datagram.frame;
				commandSlack = Min( commandSlack, AheadOfServer( lastPacketFrame, serverFrame, serverResidual ) );
				if ( static_cast<int>( received.size() ) <= datagram.frame ) {
					received.resize( datagram.frame + 1, -1 );
				}
				for ( int frame = std::max( 0, datagram.frame - datagram.count + 1 ); frame <= datagram.frame; frame++ ) {
					if ( received[frame] < 0 ) {
						received[frame] = serverNow;
					}
				}
			}
			if ( ++serverResidual >= frameMsec( serverFrame ) ) {
				serverResidual -= frameMsec( serverFrame );
				const int arrived = serverFrame < static_cast<int>( received.size() ) ? received[serverFrame] : -1;
				result.joinLate += arrived < 0 && serverNow < Evenness::JOIN_MSEC ? 1 : 0;
				if ( serverNow >= settleMsec ) {
					if ( arrived < 0 ) {
						result.late++;
					} else {
						waited += serverNow - arrived;
						waits++;
					}
				}
				serverFrame++;
				if ( ( serverFrame & 1 ) == 0 ) {
					const int ahead = AheadOfServer( lastPacketFrame, serverFrame, serverResidual );
					toClient.push_back( { serverNow + picture.oneWayMsec + jitter(), snapshotSequence++, serverFrame, 0, ahead, commandSlack } );
					commandSlack = NO_COMMAND;
				}
			}
		}

		// The client's frame, as RunFrame does it.
		if ( before ) {
			ControllerBefore::Frame( client, clientNow - lastClientMsec );
		} else {
			ClientFrame( client, clientNow - lastClientMsec, true );
		}
		lastClientMsec = clientNow;
		std::stable_sort( toClient.begin(), toClient.end(), byArrival );
		bool snapshotRead = false;
		bool resyncedNow = false;
		while ( !toClient.empty() && toClient.front().arrival <= clientNow ) {
			const Datagram snapshot = toClient.front();
			toClient.erase( toClient.begin() );
			if ( snapshot.sequence <= lastSnapshotSequence ) {
				continue;
			}
			lastSnapshotSequence = snapshot.sequence;
			client.snapshotGameFrame = snapshot.frame;
			client.snapshotGameTime = snapshot.frame * FRAME_MSEC;
			if ( waiting ) {
				client.gameTimeResidual = 0;
				waiting = false;
			}
			const bool resynced = before ? controllerBefore.Snapshot( client, snapshot.ahead ) :
				SnapshotTiming( client, snapshot.ahead, snapshot.slack );
			result.resyncs += resynced && clientNow >= settleMsec ? 1 : 0;
			resyncedNow |= resynced;
			joinSnapshots++;
			snapshotRead = true;
		}
		result.joinResyncs += resyncedNow && clientNow < Evenness::JOIN_MSEC ? 1 : 0;
		int tics = 0;
		while ( !waiting && client.gameTimeResidual + client.clientPredictTime >= frameMsec( client.gameFrame ) ) {
			const double rewind = ( before ? client.clientPrediction : client.reportedPrediction ) -
				( client.gameTime - client.snapshotGameTime );
			if ( joinSnapshots > 0 && joinSnapshots <= Evenness::JOIN_REPORTS ) {
				result.joinRewind[joinSnapshots - 1] += rewind;
				result.joinCommands[joinSnapshots - 1]++;
			}
			if ( !picture.host && clientNow >= settleMsec ) {
				result.rewind += rewind;
				result.rewindSpread += rewind * rewind;
				commands++;
			}
			const int count = AsyncClient_UsercmdsPerPacket( USERCMD_BACKUP, tics++ );
			if ( !picture.host ) {
				toServer.push_back( { clientNow + picture.oneWayMsec + jitter(), sendSequence++, client.gameFrame, count, 0, 0 } );
			}
			client.gameTimeResidual -= frameMsec( client.gameFrame );
			client.gameFrame++;
			client.gameTime = client.gameFrame * FRAME_MSEC;
		}
		if ( waiting ) {
			ready = start;		// the loading screen: nothing of the game is drawn
			continue;
		}
		const bool asks = tics > 0 || snapshotRead;		// the replayed tic that is drawn asks for the time

		const double work = tics > 0 ? 0.6 + 1.2 * unit() * unit() : 0.06;
		const double asked = start + 0.2 * work;
		double drawing = start + work;
		const double draw = 2.0 + 0.8 * unit();
		const double wait = unit();
		const double settle = 0.1 * unit();
		if ( picture.pacing == PACING_DRAW && wait < 0.92 ) {
			drawing = std::max( drawing, grid + settle );
		}
		ready = drawing + draw;
		const double shown = picture.pacing == PACING_CAP ? ready : grid + interval;
		if ( picture.pacing != PACING_CAP ) {
			ready = std::max( ready, grid + ( picture.pacing == PACING_DRAW ? draw : settle ) );
		}

		double phase;
		if ( before ) {
			if ( asks ) {
				clockBefore.Phase( client.gameTime, asked );
			}
			phase = clockBefore.Phase( client.gameTime, drawing );
		} else {
			// idAsyncClient::PresentationGameTime, and idAsyncServer's for a host
			auto ownTime = [&]( double at ) {
				return static_cast<double>( client.gameFrame ) * FRAME_MSEC + client.gameTimeResidual +
					client.clientPredictTime + ( at - clientNow );
			};
			sample.BeginFrame( start, picture.pacing == PACING_CAP ? 0 : 1, picture.hz );
			if ( asks ) {
				// Inside a tic the clock is only read. In a vehicle every replayed tic asks.
				for ( int time = std::max( client.gameTime - 4 * FRAME_MSEC, 0 ); time <= client.gameTime; time += FRAME_MSEC ) {
					clock.ReadNetwork( time, FRAME_MSEC, ownTime( sample.Sample( asked ) ) );
				}
			}
			phase = clock.NetworkPhase( client.gameTime, FRAME_MSEC, ownTime( sample.Sample( drawing ) ) );
		}
		const double own = client.gameTime - FRAME_MSEC + FRAME_MSEC * phase;
		if ( joinPictures++ == 0 ) {
			joinedAt = shown;
		} else if ( shown - joinedAt < Evenness::JOIN_MSEC ) {
			result.joinJump = std::max( result.joinJump, std::fabs( own - previousOwn - ( shown - previousShown ) * rate ) );
			result.joinBack += own < previousOwn - 0.001 ? 1 : 0;
		}
		if ( grid > settleMsec ) {
			if ( firstShown < 0.0 ) {
				firstOwn = own;
				firstShown = shown;
			} else {
				const double ideal = ( shown - previousShown ) * rate;
				result.step += ( own - previousOwn - ideal ) * ( own - previousOwn - ideal );
				result.other += ( client.gameTime - previousTime - ideal ) * ( client.gameTime - previousTime - ideal );
				result.back += own < previousOwn - 0.001 ? 1 : 0;
				result.doubles += client.gameTime - previousTime > FRAME_MSEC ? 1 : 0;
				places.push_back( own - shown * rate );
			}
		}
		previousOwn = own;
		previousShown = shown;
		previousTime = client.gameTime;
	}

	double mean = 0.0;
	for ( const double place : places ) {
		mean += place / places.size();
	}
	for ( const double place : places ) {
		result.place += ( place - mean ) * ( place - mean );
	}
	result.step = std::sqrt( result.step / places.size() );
	result.other = std::sqrt( result.other / places.size() );
	result.place = std::sqrt( result.place / places.size() );
	result.doubles /= ( previousShown - firstShown ) / 1000.0;
	result.waitMsec = waits ? waited / waits : 0.0;
	if ( commands ) {
		result.rewind /= commands;
		result.rewindSpread = std::sqrt( result.rewindSpread / commands - result.rewind * result.rewind );
	}
	result.pace = ( previousOwn - firstOwn ) / ( previousShown - firstShown ) * 1000.0;
	return result;
}

static Evenness DrawAll( Picture picture, bool before ) {
	std::vector<Evenness> runs;
	for ( const unsigned int seed : SEEDS ) {
		picture.seed = seed * 2654435761u;
		runs.push_back( Draw( picture, before ) );
	}
	auto median = [&]( double Evenness::*value ) {
		std::vector<double> values;
		for ( const Evenness &run : runs ) {
			values.push_back( run.*value );
		}
		std::sort( values.begin(), values.end() );
		return values[values.size() / 2];
	};
	Evenness all;
	all.step = median( &Evenness::step );
	all.place = median( &Evenness::place );
	all.other = median( &Evenness::other );
	all.doubles = median( &Evenness::doubles );
	all.waitMsec = median( &Evenness::waitMsec );
	all.pace = median( &Evenness::pace );
	all.rewind = median( &Evenness::rewind );
	all.rewindSpread = median( &Evenness::rewindSpread );
	for ( const Evenness &run : runs ) {
		all.late += run.late;
		all.resyncs += run.resyncs;
		all.back += run.back;
	}
	return all;
}

// The cases that miss the 5 % rule for the own view's place (#315), with what was measured
// and a bound just above it. They are misses, not passes, and are printed as such; one that
// keeps the rule after all is printed as that.
struct Miss {
	double hz;
	pacing_t pacing;
	int oneWayMsec;		// -1 for a listen host
	double longPerSecond;
	double before, now, limit;
};
static const Miss MISSES[] = {
	// A listen host under a frame cap: its tics fall due in whole milliseconds and are 4 %
	// closer together than before, against the same frames.
	{ 60.0, PACING_CAP, -1, 0.0, 0.227, 0.316, 0.33 },
	{ 60.0, PACING_CAP, -1, 0.5, 0.225, 0.326, 0.34 },
	{ 120.0, PACING_CAP, -1, 0.0, 0.226, 0.286, 0.30 },
	{ 240.0, PACING_CAP, -1, 0.0, 0.226, 0.259, 0.27 },
};

static void CheckDrawing() {
	static const char *names[] = { "cap", "V-Sync", "V-Sync in the draw" };
	const double rates[] = { 60.0, 120.0, 144.0, 240.0 };
	const pacing_t pacings[] = { PACING_CAP, PACING_SWAP, PACING_DRAW };
	const int links[][2] = { { 0, 0 }, { 30, 5 }, { 80, 20 }, { -1, 0 } };	// the last is a listen host
	const double tails[] = { 0.0, 0.5 };
	int lateBefore = 0, lateNow = 0, resyncsBefore = 0, resyncsNow = 0, clients = 0, named = 0, misses = 0;
	double waitBefore = 0.0, waitNow = 0.0;
	char what[240];
	std::printf( "drawn evenness, errors in game ms (rms, before #315 / now):\n" );
	for ( const double hz : rates ) {
		for ( const pacing_t pacing : pacings ) {
			for ( const auto &delay : links ) {
				for ( const double tail : tails ) {
					Picture picture;
					picture.hz = hz;
					picture.pacing = pacing;
					picture.host = delay[0] < 0;
					picture.oneWayMsec = std::max( 0, delay[0] );
					picture.jitterMsec = delay[1];
					picture.longPerSecond = tail;
					const Evenness before = DrawAll( picture, true );
					const Evenness now = DrawAll( picture, false );
					char where[80];
					if ( picture.host ) {
						std::snprintf( where, sizeof( where ), "%.0f Hz %s, host, %.1f long/s", hz, names[pacing], tail );
					} else {
						std::snprintf( where, sizeof( where ), "%.0f Hz %s, %d ms +-%d, %.1f long/s", hz, names[pacing],
							delay[0], delay[1], tail );
						lateBefore += before.late;
						lateNow += now.late;
						resyncsBefore += before.resyncs;
						resyncsNow += now.resyncs;
						waitBefore += before.waitMsec;
						waitNow += now.waitMsec;
						clients++;
						// A shot hits what it hit before: the rewind is the same to a few milliseconds.
						std::snprintf( what, sizeof( what ), "%s: shots are rewound as far as before (%+.1f +-%.1f against %+.1f "
							"+-%.1f ms)", where, now.rewind, now.rewindSpread, before.rewind, before.rewindSpread );
						Expect( std::fabs( now.rewind - before.rewind ) < 3.0 && now.rewindSpread < before.rewindSpread + 2.0, what );
						// Case by case: a mean over all of them hides several milliseconds in one.
						if ( tail == 0.0 ) {
							std::snprintf( what, sizeof( what ), "%s: commands wait no longer at the server than before (%.1f against "
								"%.1f ms)", where, now.waitMsec, before.waitMsec );
							Expect( now.waitMsec <= before.waitMsec, what );
						}
					}
					std::printf( "  %-44s step %.3f / %.3f, place %.3f / %.3f, remote %.2f / %.2f (double tics %.1f / %.1f a "
						"second), late %d / %d, resyncs %d / %d, wait %.1f / %.1f, rewind %+.1f+-%.1f / %+.1f+-%.1f, pace %.0f / %.0f\n", where, before.step, now.step,
						before.place, now.place, before.other, now.other, before.doubles, now.doubles, before.late, now.late,
						before.resyncs, now.resyncs, before.waitMsec, now.waitMsec, before.rewind, before.rewindSpread, now.rewind,
						now.rewindSpread, before.pace, now.pace );
					std::snprintf( what, sizeof( what ), "%s: the own view's steps are no less even than before (%.3f against "
						"%.3f ms)", where, now.step, before.step );
					Expect( now.step <= before.step * 1.05 + 0.02, what );
					const double rule = before.place * 1.05 + 0.02;
					double limit = rule;
					misses += now.place > rule ? 1 : 0;
					for ( const Miss &miss : MISSES ) {
						if ( miss.hz == hz && miss.pacing == pacing && miss.oneWayMsec == delay[0] && miss.longPerSecond == tail ) {
							limit = miss.limit;
							named++;
							std::printf( "  %s the 5 %% rule: %s: place %.3f against %.3f ms (measured %.3f against %.3f, limit "
								"%.3f)\n", now.place > rule ? "MISSED" : "Named as a miss, but keeps", where, now.place, before.place,
								miss.now, miss.before, miss.limit );
						}
					}
					std::snprintf( what, sizeof( what ), "%s: the own view keeps its place no less than before (%.3f against "
						"%.3f ms)", where, now.place, before.place );
					Expect( now.place <= limit, what );
					std::snprintf( what, sizeof( what ), "%s: the own view never runs backwards (%d)", where, now.back );
					Expect( now.back == 0, what );
					std::snprintf( what, sizeof( what ), "%s: a second of real time is a second of game time (%.1f ms)", where, now.pace );
					Expect( std::fabs( now.pace - 1000.0 ) < 1.0, what );
				}
			}
		}
	}
	// Both totals miss "no more than before", by decision (#315): with 7 ms of cover
	// (PREDICTION_REPORT_COVER_MSEC) commands wait less at the server, and a few more come late
	// after a long frame nobody saw coming. V-Sync counts twice, because a wait in the draw sends
	// the same commands; counted once, it was 43 late commands against 36 and 11 resyncs against 11.
	const struct { const char *of; int before, now, measuredBefore, measured, limit; } totals[] = {
		{ "late commands", lateBefore, lateNow, 54, 66, 68 },
		{ "resyncs", resyncsBefore, resyncsNow, 14, 20, 21 },
	};
	for ( const auto &total : totals ) {
		std::printf( "  %s no more %s than before: %d against %d (measured %d against %d, limit %d)\n",
			total.now > total.before ? "MISSED:" : "Named as a miss, but keeps", total.of, total.now, total.before,
			total.measured, total.measuredBefore, total.limit );
		std::snprintf( what, sizeof( what ), "%s: no more than the %d accepted (%d)", total.of, total.limit, total.now );
		Expect( total.now <= total.limit, what );
	}
	std::snprintf( what, sizeof( what ), "commands wait no more than a millisecond longer at the server (%.1f against %.1f ms)",
		waitNow / clients, waitBefore / clients );
	Expect( waitNow <= waitBefore + clients * 1.0, what );
	Expect( named == static_cast<int>( sizeof( MISSES ) / sizeof( MISSES[0] ) ), "every named miss is a case of this table" );
	std::printf( "%d cases of 96 miss the 5 %% rule for the place\n", misses );
	std::printf( "%d clients: late %d / %d, resyncs %d / %d, mean wait %.1f / %.1f ms\n", clients, lateBefore, lateNow,
		resyncsBefore, resyncsNow, waitBefore / clients, waitNow / clients );
}

// The first five seconds after a join, forty joins a case. Some commands are always missing:
// the first cannot arrive before the round trip is over. No case may miss more than before;
// 0 ms at a 60 fps cap does, by one command in its forty joins, and is named with a bound.
static void CheckJoins() {
	const int links[][2] = { { 0, 0 }, { 30, 5 }, { 80, 20 } };
	const double caps[] = { 60.0, 120.0 };
	const int joins = 40;
	char what[240];
	for ( const auto &delay : links ) {
		for ( const double hz : caps ) {
			Evenness all[2];
			double jump[2] = {};
			for ( int join = 0; join < joins; join++ ) {
				Picture picture;
				picture.hz = hz;
				picture.pacing = PACING_CAP;
				picture.oneWayMsec = delay[0];
				picture.jitterMsec = delay[1];
				picture.seconds = 1;
				picture.join = true;
				picture.seed = ( join + 1 ) * 2654435761u;
				for ( int now = 0; now < 2; now++ ) {
					const Evenness run = Draw( picture, now == 0 );
					all[now].joinLate += run.joinLate;
					all[now].joinResyncs += run.joinResyncs;
					all[now].joinBack += run.joinBack;
					jump[now] += run.joinJump / joins;
					for ( int i = 0; i < Evenness::JOIN_REPORTS; i++ ) {
						all[now].joinRewind[i] += run.joinRewind[i];
						all[now].joinCommands[i] += run.joinCommands[i];
					}
				}
			}
			std::printf( "joins %2d ms +-%2d, %3.0f Hz cap: late commands each %.1f / %.1f, resyncs in all %d / %d, steps back %d / %d, "
				"longest jump %.1f / %.1f ms\n", delay[0], delay[1], hz, all[0].joinLate / static_cast<double>( joins ),
				all[1].joinLate / static_cast<double>( joins ), all[0].joinResyncs, all[1].joinResyncs, all[0].joinBack,
				all[1].joinBack, jump[0], jump[1] );
			std::printf( "  rewind of the first ten reports:" );
			for ( int i = 0; i < Evenness::JOIN_REPORTS; i++ ) {
				std::printf( " %+.0f/%+.0f", all[0].joinRewind[i] / std::max( 1, all[0].joinCommands[i] ),
					all[1].joinRewind[i] / std::max( 1, all[1].joinCommands[i] ) );
			}
			std::printf( "\n" );
			const int more = all[1].joinLate - all[0].joinLate;
			const int limit = delay[0] == 0 && hz == 60.0 ? 2 : 0;
			if ( limit ) {
				std::printf( "  %s no more late commands after a join than before: %d ms, %.0f Hz cap: %d against %d (measured 1 more, limit %d)\n",
					more > 0 ? "MISSED:" : "Named as a miss, but keeps", delay[0], hz, all[1].joinLate, all[0].joinLate, limit );
			}
			std::snprintf( what, sizeof( what ), "%d ms +-%d, %.0f Hz cap: at most %d more late commands in %d joins than before (%d)",
				delay[0], delay[1], hz, limit, joins, more );
			Expect( more <= limit, what );
			std::snprintf( what, sizeof( what ), "%d ms +-%d, %.0f Hz cap: no more resyncs, steps back or longer jumps after a join than before",
				delay[0], delay[1], hz );
			Expect( all[1].joinResyncs <= all[0].joinResyncs && all[1].joinBack <= all[0].joinBack && jump[1] <= jump[0], what );
			for ( int i = 0; i < Evenness::JOIN_REPORTS; i++ ) {
				const double was = all[0].joinRewind[i] / std::max( 1, all[0].joinCommands[i] );
				const double is = all[1].joinRewind[i] / std::max( 1, all[1].joinCommands[i] );
				std::snprintf( what, sizeof( what ), "%d ms +-%d, %.0f Hz cap: report %d after a join rewinds a shot no further than before (%+.1f "
					"against %+.1f ms) and at most 20 ms too little", delay[0], delay[1], hz, i + 1, is, was );
				Expect( is <= std::max( was, 0.0 ) + 1.0 && is >= -20.0, what );
			}
		}
	}
}

int main() {
	CheckDirections();
	CheckJoins();
	CheckClosedLoop( 0, 20 );
	CheckClosedLoop( 30, 20 );
	CheckClosedLoop( 75, 20 );
	CheckHitches( 0, 0, 350, 9 );
	CheckHitches( 80, 20, 350, 9 );
	CheckHitches( 150, 20, 500, 4 );
	CheckLongFrames();
	MeasureTail();
	CheckDrawing();
	if ( failures ) {
		std::printf( "%d failure(s)\n", failures );
		return 1;
	}
	std::printf( "client prediction controller: ok\n" );
	return 0;
}

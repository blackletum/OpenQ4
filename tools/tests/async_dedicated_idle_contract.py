#!/usr/bin/env python3
"""Compile and exercise empty dedicated-server idle pausing and POSIX async sleep."""

from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from async_drop_client_contract import function_body
from presentation_clock_ownership import definition


ROOT = Path(__file__).resolve().parents[2]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


SERVER_SUPPORT = r'''
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#define ID_INLINE inline
using byte = unsigned char;

constexpr int MAX_ASYNC_CLIENTS = 32;
constexpr int MAX_MESSAGE_SIZE = 256;
constexpr int MAX_USERCMD_BACKUP = 64;
constexpr int CVAR_NETWORKSYNC = 1;
constexpr int CVAR_USERINFO = 2;
constexpr int PING_RESEND_TIME = 500;
constexpr int PENDING_USERINFO_RESERVE_BYTES = 256;
constexpr int SPLITSCREEN_PENDING_USERINFO_RESERVE_BYTES = 8192;
namespace openq4 { constexpr int MAX_SPLITSCREEN_SEATS = 4; }

template <typename T>
T Min( T a, T b ) { return a < b ? a : b; }
template <typename T>
T Max( T a, T b ) { return a > b ? a : b; }

namespace idMath {
inline int ClampInt( int min, int max, int value ) {
    if ( value < min ) return min;
    if ( value > max ) return max;
    return value;
}
}

enum netadrtype_t { NA_BAD = 0, NA_IP, NA_BOT };
struct netadr_t { netadrtype_t type = NA_IP; int port = 0; };
enum serverClientState_t { SCS_FREE = 0, SCS_ZOMBIE, SCS_PUREWAIT, SCS_CONNECTED, SCS_INGAME };
enum allowReply_t { ALLOW_YES = 0, ALLOW_BADPASS, ALLOW_NOTYET, ALLOW_NO };

struct idStr {
    std::string value;
    const char *c_str() const { return value.c_str(); }
};
struct idDict {
    void Set( const char *, const char * ) {}
};
struct idBitMsg {
    const byte *data = nullptr;
    int size = 0;
    void Init( byte *buf, int ) { data = buf; }
    void SetSize( int s ) { size = s; }
    void BeginReading() {}
};
struct usercmd_t {};
struct gameReturn_t { const char *sessionCommand = ""; };

struct TestCVar {
    int intVal = 0;
    bool modified = false;
    int GetInteger() const { return intVal; }
    bool GetBool() const { return intVal != 0; }
    const char *GetString() const { return intVal ? "1" : "0"; }
    void SetBool( bool b ) { intVal = b ? 1 : 0; }
    bool IsModified() const { return modified; }
    void ClearModified() { modified = false; }
};

struct TestCVarSystem {
    int modifiedFlags = 0;
    std::unordered_map<std::string, std::string> values;
    idDict scratch;

    void Set( const char *name, const char *value ) { values[ name ] = value; }
    void SetInt( const char *name, int value ) { values[ name ] = std::to_string( value ); }
    bool GetCVarBool( const char *name ) const {
        auto it = values.find( name );
        return it != values.end() && !it->second.empty() && std::atoi( it->second.c_str() ) != 0;
    }
    int GetCVarInteger( const char *name ) const {
        auto it = values.find( name );
        return it == values.end() ? 0 : std::atoi( it->second.c_str() );
    }
    const char *GetCVarString( const char *name ) const {
        auto it = values.find( name );
        return it == values.end() ? "" : it->second.c_str();
    }
    int GetModifiedFlags() const { return modifiedFlags; }
    void ClearModifiedFlags( int flags ) { modifiedFlags &= ~flags; }
    idDict *MoveCVarsToDict( int ) { return &scratch; }
};
static TestCVarSystem cvarStore, *cvarSystem = &cvarStore;

static int simClockMs = 0;
static int Sys_Milliseconds() { return simClockMs; }

struct TestCommon {
    int GetUserCmdMSec() const { return 16; }
    void Printf( const char *, ... ) {}
};
static TestCommon commonStore, *common = &commonStore;

struct TestSession {
    struct { idDict serverInfo; } mapSpawnData;
};
static TestSession sessLocal;

struct TestMVD {
    bool recording = false;
    bool IsRecording() const { return recording; }
};

struct idAsyncNetwork {
    static TestCVar serverDedicated;
    static TestCVar idleServer;
    static TestCVar serverMaxClientRate;
    static TestCVar serverSnapshotDelay;
    static TestMVD multiViewDemo;
    static void ExecuteSessionCommand( const char * ) {}
};
TestCVar idAsyncNetwork::serverDedicated{ 1, false };
TestCVar idAsyncNetwork::idleServer{ 0, false };
TestCVar idAsyncNetwork::serverMaxClientRate{ 16000, false };
TestCVar idAsyncNetwork::serverSnapshotDelay{ 50, false };
TestMVD idAsyncNetwork::multiViewDemo{};

static TestCVar com_showAsyncStats{ 0, false };

struct TestChannel {
    netadr_t remote{};
    netadr_t GetRemoteAddress() const { return remote; }
    void SetMaxOutgoingRate( int ) {}
    int GetMaxOutgoingRate() const { return 16000; }
    bool UnsentFragmentsLeft() const { return false; }
    bool ReadyToSend( int ) const { return true; }
};

struct serverClient_t {
    serverClientState_t clientState = SCS_FREE;
    bool dropPending = false;
    TestChannel channel{};
    int clientRate = 16000;
    unsigned int pendingUserInfo = 0;
    int lastPingTime = 0;
    int lastSnapshotGameFrame = 0;
    int statsSnapshotsSent = 0;
    int statsSnapshotBytes = 0;
    int statsSendsRefusedByRate = 0;
    int statsLateUsercmds = 0;
};

struct ScheduledPacket {
    int arrivalMs = 0;
    byte kind = 0;
};

struct TestPort {
    int port = 28004;
    std::deque<ScheduledPacket> packets;
    std::vector<int> blockingTimeouts;

    int GetPort() const { return port; }
    bool GetPacketBlocking( netadr_t &from, void *data, int &size, int maxSize, int timeout ) {
        if ( blockingTimeouts.size() > 10000 ) {
            throw std::runtime_error( "runaway GetPacketBlocking poll loop" );
        }
        blockingTimeouts.push_back( timeout );
        if ( !packets.empty() && packets.front().arrivalMs <= simClockMs ) {
            from.type = NA_IP;
            static_cast<byte *>( data )[ 0 ] = packets.front().kind;
            size = ( maxSize > 0 ) ? 1 : 0;
            packets.pop_front();
            return true;
        }
        if ( timeout < 0 ) {
            size = 0;
            return false;
        }
        // timeout == 0 is the final 1 ms spin before the next tic while wall time ticks.
        const int waitMsec = ( timeout == 0 ) ? 1 : timeout;
        const int deadline = simClockMs + waitMsec;
        if ( !packets.empty() && packets.front().arrivalMs <= deadline ) {
            simClockMs = packets.front().arrivalMs;
            from.type = NA_IP;
            static_cast<byte *>( data )[ 0 ] = packets.front().kind;
            size = ( maxSize > 0 ) ? 1 : 0;
            packets.pop_front();
            return true;
        }
        simClockMs = deadline;
        size = 0;
        return false;
    }
};

struct TestGame {
    std::function<void( int )> onRunFrame;
    int runFrameCalls = 0;
    bool pureReady = false;
    void SetServerInfo( const idDict & ) {}
    void ThrottleUserInfo() {}
    void ResetForMapLoad() { pureReady = false; }
    allowReply_t ServerAllowClient( std::string &reason ) const {
        if ( cvarSystem->GetCVarInteger( "si_pure" ) != 0 && !pureReady ) {
            reason = "#str_107139";
            return ALLOW_NOTYET;
        }
        reason.clear();
        return ALLOW_YES;
    }
    gameReturn_t RunFrame( const usercmd_t *, int, bool, int serverGameFrame ) {
        ++runFrameCalls;
        pureReady = true;
        if ( onRunFrame ) {
            onRunFrame( serverGameFrame );
        }
        return {};
    }
};
static TestGame gameStore, *game = &gameStore;

static inline void AsyncServer_SendFragmentBurst( TestChannel &, TestPort &, int ) {}

/* @SERVER_CONST_AND_HELPERS@ */

struct idAsyncServer {
    bool active = true;
    int realTime = 0;
    int serverTime = 0;
    int localClientNum = -1;
    int gameFrame = 0;
    int gameTime = 0;
    int gameTimeResidual = 0;
    int nextAsyncStatsTime = 0;
    TestPort serverPort;
    serverClient_t clients[ MAX_ASYNC_CLIENTS ]{};
    usercmd_t userCmds[ MAX_USERCMD_BACKUP ][ MAX_ASYNC_CLIENTS ]{};

    std::vector<int> heartbeatTimes;
    std::vector<int> timeoutCheckTimes;
    std::vector<int> queryHandledTimes;
    std::vector<int> emptySendTimes;
    int rconSeenResidual = -1;
    int joinSeenServerTime = -1;
    int joinSeenResidual = -1;
    std::function<bool( byte )> onPacket;

    int UpdateTime( int clamp ) {
        const int time = Sys_Milliseconds();
        const int msec = idMath::ClampInt( 0, clamp, time - realTime );
        realTime = time;
        serverTime += msec;
        return msec;
    }
    int GetNumClients() const {
        int ret = 0;
        for ( int i = 0; i < MAX_ASYNC_CLIENTS; i++ ) {
            if ( clients[ i ].clientState >= SCS_CONNECTED ) {
                ret++;
            }
        }
        return ret;
    }
    int GetNumIdleClients() const { return 0; }
    int GetDelay() const { return gameTimeResidual; }
    int GetOutgoingRate() const { return 0; }
    int GetIncomingRate() const { return 0; }
    int GetClientOutgoingRate( int ) const { return -1; }
    int GetClientIncomingRate( int ) const { return -1; }
    float GetClientOutgoingCompression( int ) const { return 0.0f; }
    float GetClientIncomingCompression( int ) const { return 0.0f; }
    void ProcessConnectionLessMessages() {}
    void MasterHeartbeat() { heartbeatTimes.push_back( serverTime ); }
    void DropClient( int slot, const char * ) { clients[ slot ].clientState = SCS_ZOMBIE; }
    void CheckClientTimeouts() { timeoutCheckTimes.push_back( serverTime ); }
    void ExecuteMapChange() {
        serverTime = 0;
        gameFrame = 0;
        gameTime = 0;
        gameTimeResidual = 0;
        game->ResetForMapLoad();
    }
    void SendSyncedCvarsBroadcast( const idDict & ) {}
    void SendUserInfoBroadcast( int, const idDict & ) {}
    void LocalClientInput() {}
    void DuplicateUsercmds( int, int ) {}
    void CountLateUsercmds( int ) {}
    void SendPendingUserInfo( int, int ) {}
    bool IsNetworklessClient( int slot ) const { return slot == localClientNum; }
    int GetSplitGroupClients( int slot, int *group ) const { group[0] = slot; return 1; }
    void SendPingToClient( int ) {}
    bool SendSnapshotToClient( int ) { return true; }
    void SendEmptyToClient( int ) { emptySendTimes.push_back( serverTime ); }
    void FlushVoiceMessages() {}
    void UpdateAsyncStatsAvg() {}
    void GetAsyncStatsAvgMsg( idStr & ) {}
    bool ProcessMessage( const netadr_t &, idBitMsg &msg ) {
        const byte kind = ( msg.data != nullptr && msg.size > 0 ) ? msg.data[ 0 ] : 0;
        if ( onPacket ) {
            return onPacket( kind );
        }
        return false;
    }

    bool ShouldPauseEmptyDedicated( void ) const;
    void RunFrame( bool allowBlocking );
};

/* @SERVER_METHODS@ */
'''

SERVER_MAIN = r'''
static void check( bool ok, const char *message ) {
    if ( !ok ) {
        throw std::runtime_error( message );
    }
}

static void resetEnv( idAsyncServer &srv, bool freshMap = false ) {
    simClockMs = 0;
    cvarStore = TestCVarSystem{};
    cvarStore.SetInt( "bot_enable", 1 );
    cvarStore.SetInt( "bot_minPlayers", 0 );
    cvarStore.SetInt( "bot_withHumans", 0 );
    cvarStore.SetInt( "si_pure", 1 );
    cvarStore.Set( "g_autoExecAfterMapLoad", "" );
    cvarStore.SetInt( "g_serverShutdownPending", 0 );
    idAsyncNetwork::serverDedicated.intVal = 1;
    idAsyncNetwork::idleServer.intVal = 0;
    idAsyncNetwork::multiViewDemo.recording = false;
    gameStore = TestGame{};
    srv = idAsyncServer{};
    if ( !freshMap ) {
        srv.gameFrame = 1;
        srv.gameTime = 16;
        gameStore.pureReady = true;
    }
}

int main() {
    try {
        idAsyncServer srv;

        // 1. Empty dedicated server with bot fill off (after initial post-load
        // frame): pauses on 100 ms waits, advances serverTime and runs
        // housekeeping, runs 0 game frames.
        resetEnv( srv );
        for ( int pass = 0; pass < 50; ++pass ) {
            srv.RunFrame( true );
        }
        check( simClockMs == 5000 && srv.serverTime == 5000, "empty dedicated server clock did not advance 5000 ms" );
        check( gameStore.runFrameCalls == 0 && srv.gameFrame == 1 && srv.gameTime == 16 && srv.gameTimeResidual == 0,
               "empty dedicated server simulated game frames while idle" );
        check( srv.heartbeatTimes.size() == 50 && srv.timeoutCheckTimes.size() == 50,
               "empty dedicated server skipped housekeeping" );
        check( srv.serverPort.blockingTimeouts.size() == 50, "empty dedicated server woke more than once per 100 ms" );
        for ( int t : srv.serverPort.blockingTimeouts ) {
            check( t == DEDICATED_IDLE_PACKET_MSEC, "empty dedicated server did not wait for DEDICATED_IDLE_PACKET_MSEC" );
        }

        // 1b. With a player, a minute is a minute: a frame counts 16 ms of game time and
        // runs every 16 ms (#315). 1000/60 ms apart ran every match 4% slow.
        resetEnv( srv, true );
        srv.clients[ 0 ].clientState = SCS_INGAME;
        srv.clients[ 0 ].channel.remote.type = NA_IP;
        while ( simClockMs < 60000 ) {
            srv.RunFrame( true );
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        srv.RunFrame( false );
        check( simClockMs < 60016 && gameStore.runFrameCalls == simClockMs / 16 && srv.gameFrame == simClockMs / 16 &&
               srv.gameTime + srv.gameTimeResidual == simClockMs,
               "a minute of a network game does not last a minute" );

        // 1c. net_serverSnapshotDelay is met by the nearest whole number of 16 ms frames: the
        // default of 33 by two, 50 by three.
        const int intervals[][2] = { { 0, 1 }, { 16, 1 }, { 20, 1 }, { 33, 2 }, { 50, 3 }, { 66, 4 }, { 80, 5 }, { 100, 6 } };
        for ( const auto &interval : intervals ) {
            idAsyncNetwork::serverSnapshotDelay.intVal = interval[ 0 ];
            check( AsyncServer_SnapshotFrameInterval() == interval[ 1 ], "net_serverSnapshotDelay gives another interval" );
        }
        idAsyncNetwork::serverSnapshotDelay.intVal = 50;

        // 2. Fresh dedicated map with bot_enable 1 and bot_minPlayers 2:
        // must keep ticking so rvBotManager::CheckMinPlayers() runs and adds bots.
        resetEnv( srv, true );
        cvarStore.SetInt( "bot_enable", 1 );
        cvarStore.SetInt( "bot_minPlayers", 2 );
        int addBotAtMs = -1;
        gameStore.onRunFrame = [&]( int ) {
            if ( addBotAtMs < 0 ) {
                addBotAtMs = srv.serverTime;
                srv.clients[ 0 ].clientState = SCS_INGAME;
                srv.clients[ 0 ].channel.remote.type = NA_BOT;
            }
        };
        while ( simClockMs < 100 && addBotAtMs < 0 ) {
            srv.RunFrame( true );
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        check( addBotAtMs >= 16 && addBotAtMs <= 20, "fresh dedicated map with bot_minPlayers 2 did not attempt AddBot on the first tic" );
        check( srv.GetNumClients() == 1 && !srv.ShouldPauseEmptyDedicated(), "bot client did not keep server active" );

        // 3. Bot fill disabled (bot_enable 0, bot_minPlayers 2) pauses, then
        // re-enabling bot_enable 1 on the already-empty server wakes and adds a bot.
        resetEnv( srv );
        cvarStore.SetInt( "bot_enable", 0 );
        cvarStore.SetInt( "bot_minPlayers", 2 );
        for ( int pass = 0; pass < 10; ++pass ) {
            srv.RunFrame( true );
        }
        check( simClockMs == 1000 && gameStore.runFrameCalls == 0, "bot_enable 0 did not allow empty dedicated server to pause" );
        cvarStore.SetInt( "bot_enable", 1 );
        addBotAtMs = -1;
        gameStore.onRunFrame = [&]( int ) {
            if ( addBotAtMs < 0 ) {
                addBotAtMs = srv.serverTime;
                srv.clients[ 0 ].clientState = SCS_INGAME;
                srv.clients[ 0 ].channel.remote.type = NA_BOT;
            }
        };
        while ( simClockMs < 1100 && addBotAtMs < 0 ) {
            srv.RunFrame( true );
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        check( addBotAtMs >= 1016 && addBotAtMs <= 1020, "enabling bot_enable on an already empty server did not trigger AddBot" );

        // 4. RCON enables bot_minPlayers 2 at +80 ms into an idle wait:
        // idle wait is discarded (no 5-frame burst), then the next pass runs 1 frame and adds a bot.
        resetEnv( srv );
        for ( int pass = 0; pass < 5; ++pass ) {
            srv.RunFrame( true );
        }
        check( simClockMs == 500 && gameStore.runFrameCalls == 0, "pre-rcon idle wait ran frames" );
        srv.serverPort.packets.push_back( { 580, 'R' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'R' ) {
                srv.rconSeenResidual = srv.gameTimeResidual;
                cvarStore.SetInt( "bot_minPlayers", 2 );
                return true;
            }
            return false;
        };
        srv.RunFrame( true );
        check( simClockMs == 580 && srv.rconSeenResidual == 0 && srv.gameTimeResidual == 0 && gameStore.runFrameCalls == 0,
               "RCON waking an empty wait leaked idle residual" );
        addBotAtMs = -1;
        gameStore.onRunFrame = [&]( int ) {
            if ( addBotAtMs < 0 ) {
                addBotAtMs = srv.serverTime;
                srv.clients[ 0 ].clientState = SCS_INGAME;
                srv.clients[ 0 ].channel.remote.type = NA_BOT;
            }
        };
        while ( simClockMs < 650 && addBotAtMs < 0 ) {
            srv.RunFrame( true );
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        check( addBotAtMs >= 596 && addBotAtMs <= 600 && gameStore.runFrameCalls == 1,
               "enabling bot_minPlayers via RCON did not run a single clean frame" );

        // 4b. bot_withHumans 1: bot_minPlayers must not keep an empty dedicated
        // server ticking. RCON can still set bot_minPlayers, but with no humans
        // the fill target stays zero and the idle pause continues.
        resetEnv( srv );
        cvarStore.SetInt( "bot_withHumans", 1 );
        for ( int pass = 0; pass < 5; ++pass ) {
            srv.RunFrame( true );
        }
        check( simClockMs == 500 && gameStore.runFrameCalls == 0, "pre-rcon idle wait with bot_withHumans ran frames" );
        srv.serverPort.packets.push_back( { 580, 'R' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'R' ) {
                srv.rconSeenResidual = srv.gameTimeResidual;
                cvarStore.SetInt( "bot_minPlayers", 2 );
                return true;
            }
            return false;
        };
        srv.RunFrame( true );
        check( simClockMs == 580 && srv.rconSeenResidual == 0 && srv.gameTimeResidual == 0 && gameStore.runFrameCalls == 0,
               "RCON waking an empty wait with bot_withHumans leaked idle residual" );
        check( srv.ShouldPauseEmptyDedicated(), "bot_withHumans left bot_minPlayers ticking an empty server" );
        srv.serverPort.blockingTimeouts.clear();
        for ( int pass = 0; pass < 5; ++pass ) {
            srv.RunFrame( true );
        }
        check( gameStore.runFrameCalls == 0 && srv.serverPort.blockingTimeouts.size() == 5,
               "bot_withHumans did not keep the empty dedicated server paused after bot_minPlayers was set" );

        // 4c. Last human leaves with bot_withHumans 1 and bot_minPlayers 2:
        // remaining bot slots (both autofill and manual addbot bots) keep the
        // dedicated server ticking until CheckMinPlayers removes every bot,
        // then the empty dedicated server returns to 100 ms idle waits.
        resetEnv( srv );
        cvarStore.SetInt( "bot_withHumans", 1 );
        cvarStore.SetInt( "bot_minPlayers", 2 );
        srv.clients[ 0 ].clientState = SCS_INGAME;
        srv.clients[ 0 ].channel.remote.type = NA_IP;
        srv.clients[ 1 ].clientState = SCS_INGAME;
        srv.clients[ 1 ].channel.remote.type = NA_BOT; // autofill bot
        srv.clients[ 2 ].clientState = SCS_INGAME;
        srv.clients[ 2 ].channel.remote.type = NA_BOT; // manual addbot bot
        int botsRemoved = 0;
        gameStore.onRunFrame = [&]( int ) {
            bool humanPresent = false;
            for ( int i = 0; i < MAX_ASYNC_CLIENTS; ++i ) {
                if ( srv.clients[ i ].clientState >= SCS_PUREWAIT &&
                     srv.clients[ i ].channel.remote.type != NA_BOT ) {
                    humanPresent = true;
                }
            }
            if ( !humanPresent ) {
                for ( int i = MAX_ASYNC_CLIENTS - 1; i >= 0; --i ) {
                    if ( srv.clients[ i ].clientState >= SCS_PUREWAIT &&
                         srv.clients[ i ].channel.remote.type == NA_BOT ) {
                        srv.clients[ i ].clientState = SCS_ZOMBIE;
                        ++botsRemoved;
                        break;
                    }
                }
            }
        };
        srv.serverPort.packets.push_back( { 5, 'D' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'D' ) {
                srv.clients[ 0 ].clientState = SCS_ZOMBIE;
            }
            return false;
        };
        srv.RunFrame( true );
        if ( botsRemoved < 2 ) {
            check( !srv.ShouldPauseEmptyDedicated(), "server paused before all remaining bots were removed" );
        }
        while ( simClockMs < 120 && botsRemoved < 2 ) {
            srv.RunFrame( true );
            if ( botsRemoved == 1 ) {
                check( !srv.ShouldPauseEmptyDedicated(), "server paused while a manual bot still held a slot" );
            }
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        check( botsRemoved == 2 && srv.clients[ 1 ].clientState == SCS_ZOMBIE &&
               srv.clients[ 2 ].clientState == SCS_ZOMBIE,
               "bot_withHumans did not remove both autofill and manual bots after the last human left" );
        check( srv.ShouldPauseEmptyDedicated(), "server did not resume idle pause after bot_withHumans cleared every bot" );
        const int framesAfterHumansLeft = gameStore.runFrameCalls;
        srv.serverPort.blockingTimeouts.clear();
        for ( int pass = 0; pass < 5; ++pass ) {
            srv.RunFrame( true );
        }
        check( gameStore.runFrameCalls == framesAfterHumansLeft && srv.serverPort.blockingTimeouts.size() == 5,
               "server did not stay paused after bot_withHumans removed the last bot" );

        // 4d. Last human leaves with bot_withHumans 1 and bot_minPlayers 0 while
        // a manually added (addbot) bot is present: the bot slot keeps the
        // dedicated server ticking until CheckMinPlayers removes it, then the
        // server enters 100 ms idle waits.
        resetEnv( srv );
        cvarStore.SetInt( "bot_withHumans", 1 );
        cvarStore.SetInt( "bot_minPlayers", 0 );
        srv.clients[ 0 ].clientState = SCS_INGAME;
        srv.clients[ 0 ].channel.remote.type = NA_IP;
        srv.clients[ 1 ].clientState = SCS_INGAME;
        srv.clients[ 1 ].channel.remote.type = NA_BOT;
        bool manualBotRemoved = false;
        gameStore.onRunFrame = [&]( int ) {
            bool humanPresent = false;
            for ( int i = 0; i < MAX_ASYNC_CLIENTS; ++i ) {
                if ( srv.clients[ i ].clientState >= SCS_PUREWAIT &&
                     srv.clients[ i ].channel.remote.type != NA_BOT ) {
                    humanPresent = true;
                }
            }
            if ( !humanPresent && srv.clients[ 1 ].clientState >= SCS_PUREWAIT ) {
                srv.clients[ 1 ].clientState = SCS_ZOMBIE;
                manualBotRemoved = true;
            }
        };
        srv.serverPort.packets.push_back( { 5, 'D' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'D' ) {
                srv.clients[ 0 ].clientState = SCS_ZOMBIE;
            }
            return false;
        };
        srv.RunFrame( true );
        if ( !manualBotRemoved ) {
            check( !srv.ShouldPauseEmptyDedicated(), "server paused before remaining manual bot was removed" );
        }
        while ( simClockMs < 80 && !manualBotRemoved ) {
            srv.RunFrame( true );
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        check( manualBotRemoved && srv.clients[ 1 ].clientState == SCS_ZOMBIE,
               "bot_withHumans with bot_minPlayers 0 did not remove manual bot after the last human left" );
        check( srv.ShouldPauseEmptyDedicated(), "server did not enter idle pause after removing manual bot" );
        const int framesAfterManualDrain = gameStore.runFrameCalls;
        srv.serverPort.blockingTimeouts.clear();
        for ( int pass = 0; pass < 5; ++pass ) {
            srv.RunFrame( true );
        }
        check( gameStore.runFrameCalls == framesAfterManualDrain && srv.serverPort.blockingTimeouts.size() == 5,
               "server did not stay paused after bot_withHumans removed the manual bot" );

        // 4e. Persistent bot on an empty dedicated server with bot_withHumans 1:
        // when the last human leaves, the normal addbot bot drains while the
        // persistent bot stays in its client slot and keeps the dedicated server
        // ticking; once an admin removes the persistent bot, the server enters
        // 100 ms idle waits.
        resetEnv( srv );
        cvarStore.SetInt( "bot_withHumans", 1 );
        cvarStore.SetInt( "bot_minPlayers", 2 );
        srv.clients[ 0 ].clientState = SCS_INGAME;
        srv.clients[ 0 ].channel.remote.type = NA_IP;
        srv.clients[ 1 ].clientState = SCS_INGAME;
        srv.clients[ 1 ].channel.remote.type = NA_BOT; // persistent bot
        srv.clients[ 2 ].clientState = SCS_INGAME;
        srv.clients[ 2 ].channel.remote.type = NA_BOT; // normal addbot bot
        bool normalBotRemoved = false;
        gameStore.onRunFrame = [&]( int ) {
            bool humanPresent = false;
            for ( int i = 0; i < MAX_ASYNC_CLIENTS; ++i ) {
                if ( srv.clients[ i ].clientState >= SCS_PUREWAIT &&
                     srv.clients[ i ].channel.remote.type != NA_BOT ) {
                    humanPresent = true;
                }
            }
            if ( !humanPresent && srv.clients[ 2 ].clientState >= SCS_PUREWAIT ) {
                srv.clients[ 2 ].clientState = SCS_ZOMBIE;
                normalBotRemoved = true;
            }
        };
        srv.serverPort.packets.push_back( { 5, 'D' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'D' ) {
                srv.clients[ 0 ].clientState = SCS_ZOMBIE;
            }
            return false;
        };
        srv.RunFrame( true );
        while ( simClockMs < 80 && !normalBotRemoved ) {
            srv.RunFrame( true );
            if ( srv.gameTimeResidual < common->GetUserCmdMSec() ) {
                ++simClockMs;
            }
        }
        check( normalBotRemoved && srv.clients[ 2 ].clientState == SCS_ZOMBIE &&
               srv.clients[ 1 ].clientState == SCS_INGAME,
               "normal bot was not drained while persistent bot stayed" );
        check( !srv.ShouldPauseEmptyDedicated(),
               "dedicated server paused while a persistent bot still occupied a client slot" );
        // Admin removes the persistent bot; once no bots remain, server pauses.
        srv.clients[ 1 ].clientState = SCS_ZOMBIE;
        check( srv.ShouldPauseEmptyDedicated(),
               "dedicated server did not resume idle pause after admin removed the persistent bot" );
        const int framesAfterPersistentKick = gameStore.runFrameCalls;
        srv.serverPort.blockingTimeouts.clear();
        for ( int pass = 0; pass < 5; ++pass ) {
            srv.RunFrame( true );
        }
        check( gameStore.runFrameCalls == framesAfterPersistentKick && srv.serverPort.blockingTimeouts.size() == 5,
               "server did not stay paused after admin removed the last persistent bot" );

        // 5. 40 OOB queries spaced 50 ms apart followed by a client join at 2050 ms:
        // housekeeping must keep running every <= 100 ms throughout the query stream,
        // 0 game frames during queries, and the join pass runs 1 frame (not 123).
        resetEnv( srv );
        for ( int q = 1; q <= 40; ++q ) {
            srv.serverPort.packets.push_back( { q * 50, 'Q' } );
        }
        srv.serverPort.packets.push_back( { 2050, 'J' } );
        int framesDuringQueries = 0;
        int joinPassFrames = 0;
        bool joined = false;
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'Q' ) {
                srv.queryHandledTimes.push_back( srv.serverTime );
                return false;
            }
            if ( kind == 'J' ) {
                srv.joinSeenServerTime = srv.serverTime;
                srv.joinSeenResidual = srv.gameTimeResidual;
                srv.clients[ 0 ].clientState = SCS_CONNECTED;
                joined = true;
                return false;
            }
            return false;
        };
        while ( !joined ) {
            const int before = gameStore.runFrameCalls;
            srv.RunFrame( true );
            if ( !joined ) {
                framesDuringQueries += ( gameStore.runFrameCalls - before );
            } else {
                joinPassFrames = gameStore.runFrameCalls - before;
            }
        }
        check( srv.queryHandledTimes.size() == 40, "not all 40 queries were answered" );
        for ( int q = 0; q < 40; ++q ) {
            check( srv.queryHandledTimes[ q ] == ( q + 1 ) * 50, "query was not answered immediately on arrival" );
        }
        check( framesDuringQueries == 0, "queries on an empty server triggered game simulation" );
        int heartbeatsBeforeJoin = 0;
        int timeoutsBeforeJoin = 0;
        int prevHb = 0;
        for ( int t : srv.heartbeatTimes ) {
            if ( t <= 2000 ) {
                check( t - prevHb <= DEDICATED_IDLE_PACKET_MSEC, "MasterHeartbeat was deferred past 100 ms under continuous queries" );
                prevHb = t;
                ++heartbeatsBeforeJoin;
            }
        }
        int prevTo = 0;
        for ( int t : srv.timeoutCheckTimes ) {
            if ( t <= 2000 ) {
                check( t - prevTo <= DEDICATED_IDLE_PACKET_MSEC, "CheckClientTimeouts was deferred past 100 ms under continuous queries" );
                prevTo = t;
                ++timeoutsBeforeJoin;
            }
        }
        check( heartbeatsBeforeJoin >= 20 && timeoutsBeforeJoin >= 20,
               "housekeeping did not run regularly across 40 queries spaced 50 ms apart" );
        check( srv.joinSeenServerTime == 2050 && srv.joinSeenResidual == 0,
               "join after query stream did not see updated serverTime with discarded idle residual" );
        check( joinPassFrames == 1, "join after 2000 ms of queries fast-forwarded multiple game frames" );

        // 6. Join 90 ms into a 100 ms empty wait:
        // idle wait must be discarded before ProcessMessage moves client to SCS_CONNECTED,
        // running 1 game frame (not 5).
        resetEnv( srv );
        srv.serverPort.packets.push_back( { 90, 'J' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'J' ) {
                srv.joinSeenServerTime = srv.serverTime;
                srv.joinSeenResidual = srv.gameTimeResidual;
                srv.clients[ 0 ].clientState = SCS_CONNECTED;
            }
            return false;
        };
        srv.RunFrame( true );
        check( srv.joinSeenServerTime == 90 && srv.joinSeenResidual == 0,
               "join 90 ms into empty wait did not discard idle time before ProcessMessage" );
        check( gameStore.runFrameCalls == 1, "join 90 ms into empty wait ran catch-up game frames" );

        // 7. Last client disconnects mid-pass:
        // exits immediately for housekeeping and final sends without sleeping 100 ms,
        // runs 0 empty game frames, then idles on 100 ms waits while SCS_ZOMBIE expires.
        resetEnv( srv );
        srv.clients[ 0 ].clientState = SCS_INGAME;
        srv.serverPort.packets.push_back( { 5, 'D' } );
        srv.onPacket = [&]( byte kind ) -> bool {
            if ( kind == 'D' ) {
                srv.clients[ 0 ].clientState = SCS_ZOMBIE;
            }
            return false;
        };
        srv.RunFrame( true );
        check( simClockMs == 5 && srv.heartbeatTimes.size() == 1 && srv.heartbeatTimes[ 0 ] == 5,
               "disconnect pass stalled before running housekeeping" );
        check( srv.emptySendTimes.size() == 1 && srv.emptySendTimes[ 0 ] == 5,
               "disconnect pass did not flush final sends for zombie slot" );
        check( gameStore.runFrameCalls == 0 && srv.gameTimeResidual == 0,
               "disconnect pass simulated empty game frames" );
        srv.serverPort.blockingTimeouts.clear();
        srv.RunFrame( true );
        check( simClockMs == 105 && srv.serverPort.blockingTimeouts.size() == 1 &&
               srv.serverPort.blockingTimeouts[ 0 ] == DEDICATED_IDLE_PACKET_MSEC && gameStore.runFrameCalls == 0,
               "post-disconnect pass with zombie client did not enter idle wait" );

        // 8. Guardrails that keep an empty server ticking:
        // fresh map (gameFrame == 0), SCS_PUREWAIT, bot_minPlayers (unless
        // bot_withHumans 1 with no bots), g_autoExecAfterMapLoad,
        // g_serverShutdownPending, MVD recording, listen server.
        resetEnv( srv );
        check( srv.ShouldPauseEmptyDedicated(), "baseline empty dedicated server should pause" );
        srv.gameFrame = 0;
        check( !srv.ShouldPauseEmptyDedicated(), "fresh map (gameFrame == 0) must run its initial frame before pausing" );
        srv.gameFrame = 1;
        check( srv.ShouldPauseEmptyDedicated(), "settled empty dedicated server should resume pausing" );
        srv.clients[ 0 ].clientState = SCS_PUREWAIT;
        check( !srv.ShouldPauseEmptyDedicated(), "SCS_PUREWAIT client must not pause server" );
        srv.clients[ 0 ].clientState = SCS_FREE;
        cvarStore.SetInt( "bot_minPlayers", 1 );
        check( !srv.ShouldPauseEmptyDedicated(), "bot_minPlayers > 0 must not pause server by default" );
        cvarStore.SetInt( "bot_withHumans", 1 );
        check( srv.ShouldPauseEmptyDedicated(), "bot_withHumans must allow pause when bot_minPlayers has no humans or bots" );
        srv.clients[ 0 ].clientState = SCS_INGAME;
        srv.clients[ 0 ].channel.remote.type = NA_BOT;
        check( !srv.ShouldPauseEmptyDedicated(), "active bot slot must not pause server even with bot_withHumans 1" );
        srv.clients[ 0 ].clientState = SCS_FREE;
        cvarStore.SetInt( "bot_withHumans", 0 );
        cvarStore.SetInt( "bot_minPlayers", 0 );
        cvarStore.Set( "g_autoExecAfterMapLoad", "smoke.cfg" );
        check( !srv.ShouldPauseEmptyDedicated(), "pending g_autoExecAfterMapLoad must not pause server" );
        cvarStore.Set( "g_autoExecAfterMapLoad", "" );
        cvarStore.SetInt( "g_serverShutdownPending", 1 );
        check( !srv.ShouldPauseEmptyDedicated(), "pending serverShutdown must not pause server" );
        cvarStore.SetInt( "g_serverShutdownPending", 0 );
        idAsyncNetwork::multiViewDemo.recording = true;
        check( !srv.ShouldPauseEmptyDedicated(), "active MVD recording must not pause server" );
        idAsyncNetwork::multiViewDemo.recording = false;
        idAsyncNetwork::serverDedicated.intVal = 0;
        check( !srv.ShouldPauseEmptyDedicated(), "listen server must never use empty dedicated pause" );

        // 9. Pure dedicated server join-deadlock regression:
        // A freshly spawned or rotated map resets pureReady to false until
        // idMultiplayerGame::Run() runs on frame 0. Both bot_minPlayers 0 and
        // bot_withHumans 1 (with bot_minPlayers > 0) must run frame 0 so
        // pureReady becomes true, then pause while empty, and admit a pure
        // client instead of returning ALLOW_NOTYET (#str_107139) forever.
        auto verifyFreshPureJoinCycle = [&]( const char *label, int botMinPlayers, int botWithHumans ) {
            resetEnv( srv, true );
            cvarStore.SetInt( "si_pure", 1 );
            cvarStore.SetInt( "bot_enable", 1 );
            cvarStore.SetInt( "bot_minPlayers", botMinPlayers );
            cvarStore.SetInt( "bot_withHumans", botWithHumans );

            std::string denyReason;
            check( gameStore.ServerAllowClient( denyReason ) == ALLOW_NOTYET && denyReason == "#str_107139",
                   ( std::string( label ) + ": fresh pure map did not gate connects before frame 0" ).c_str() );
            check( !srv.ShouldPauseEmptyDedicated(),
                   ( std::string( label ) + ": fresh pure map paused before running initial frame" ).c_str() );

            // Initial post-load pass runs frame 0 and marks pureReady.
            srv.RunFrame( true );
            check( gameStore.runFrameCalls == 1 && srv.gameFrame == 1 && gameStore.pureReady,
                   ( std::string( label ) + ": initial post-load pass did not reach pureReady" ).c_str() );
            check( srv.GetNumClients() == 0,
                   ( std::string( label ) + ": empty server unexpectedly populated clients on frame 0" ).c_str() );
            check( srv.ShouldPauseEmptyDedicated(),
                   ( std::string( label ) + ": server did not pause after reaching pureReady while empty" ).c_str() );

            // Subsequent empty passes stay paused on 100 ms waits with 0 extra frames.
            srv.serverPort.blockingTimeouts.clear();
            for ( int pass = 0; pass < 5; ++pass ) {
                srv.RunFrame( true );
            }
            check( gameStore.runFrameCalls == 1 && srv.serverPort.blockingTimeouts.size() == 5,
                   ( std::string( label ) + ": pure-ready empty server did not stay paused" ).c_str() );
            for ( int t : srv.serverPort.blockingTimeouts ) {
                check( t == DEDICATED_IDLE_PACKET_MSEC,
                       ( std::string( label ) + ": pure-ready empty server did not wait DEDICATED_IDLE_PACKET_MSEC" ).c_str() );
            }

            // A connecting client arriving while paused passes pure readiness and wakes the server.
            const int connectArrivalMs = simClockMs + 40;
            allowReply_t connectReply = ALLOW_NO;
            std::string connectReason;
            srv.serverPort.packets.push_back( { connectArrivalMs, 'C' } );
            srv.onPacket = [&]( byte kind ) -> bool {
                if ( kind == 'C' ) {
                    connectReply = gameStore.ServerAllowClient( connectReason );
                    if ( connectReply == ALLOW_YES ) {
                        srv.clients[ 0 ].clientState = SCS_CONNECTED;
                    }
                }
                return false;
            };
            srv.RunFrame( true );
            check( connectReply == ALLOW_YES && connectReason.empty() && srv.GetNumClients() == 1,
                   ( std::string( label ) + ": pure client was refused instead of connecting" ).c_str() );
            check( !srv.ShouldPauseEmptyDedicated() && gameStore.runFrameCalls == 2,
                   ( std::string( label ) + ": connected client did not wake simulation cleanly" ).c_str() );

            // Now empty the server and trigger a map change / rotation:
            // ExecuteMapChange resets gameFrame and pureReady, so the rotated map
            // must also run frame 0, become pureReady, pause, and accept clients.
            srv.clients[ 0 ].clientState = SCS_FREE;
            srv.onPacket = nullptr;
            srv.ExecuteMapChange();
            check( srv.gameFrame == 0 && !gameStore.pureReady,
                   ( std::string( label ) + ": map change did not reset gameFrame and pureReady" ).c_str() );
            check( gameStore.ServerAllowClient( denyReason ) == ALLOW_NOTYET && denyReason == "#str_107139",
                   ( std::string( label ) + ": rotated pure map did not gate connects before frame 0" ).c_str() );
            check( !srv.ShouldPauseEmptyDedicated(),
                   ( std::string( label ) + ": rotated pure map paused before running initial frame" ).c_str() );

            const int framesBeforeRotation = gameStore.runFrameCalls;
            srv.RunFrame( true );
            check( gameStore.runFrameCalls == framesBeforeRotation + 1 && srv.gameFrame == 1 && gameStore.pureReady,
                   ( std::string( label ) + ": rotated map did not run initial frame to reach pureReady" ).c_str() );
            check( srv.ShouldPauseEmptyDedicated(),
                   ( std::string( label ) + ": rotated map did not re-enter idle pause once pureReady" ).c_str() );

            srv.serverPort.blockingTimeouts.clear();
            for ( int pass = 0; pass < 5; ++pass ) {
                srv.RunFrame( true );
            }
            check( gameStore.runFrameCalls == framesBeforeRotation + 1 && srv.serverPort.blockingTimeouts.size() == 5,
                   ( std::string( label ) + ": rotated pure-ready empty server did not stay paused" ).c_str() );
            for ( int t : srv.serverPort.blockingTimeouts ) {
                check( t == DEDICATED_IDLE_PACKET_MSEC,
                       ( std::string( label ) + ": rotated empty server did not wait DEDICATED_IDLE_PACKET_MSEC" ).c_str() );
            }

            connectReply = ALLOW_NO;
            connectReason = "unset";
            srv.serverPort.packets.push_back( { simClockMs + 30, 'C' } );
            srv.onPacket = [&]( byte kind ) -> bool {
                if ( kind == 'C' ) {
                    connectReply = gameStore.ServerAllowClient( connectReason );
                    if ( connectReply == ALLOW_YES ) {
                        srv.clients[ 0 ].clientState = SCS_CONNECTED;
                    }
                }
                return false;
            };
            srv.RunFrame( true );
            check( connectReply == ALLOW_YES && connectReason.empty() && srv.GetNumClients() == 1,
                   ( std::string( label ) + ": pure client was refused after map rotation" ).c_str() );
        };

        verifyFreshPureJoinCycle( "pure empty (bot_minPlayers 0)", 0, 0 );
        verifyFreshPureJoinCycle( "pure empty (bot_withHumans 1)", 4, 1 );

        std::puts( "dedicated empty idle server loop: PASS" );
        return 0;
    } catch ( const std::exception &e ) {
        std::fprintf( stderr, "FAIL: %s\n", e.what() );
        return 1;
    }
}
'''


TIMER_SUPPORT = r'''
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

static void require( bool ok, const char *message ) {
    if ( !ok ) {
        throw std::runtime_error( message );
    }
}

static int simNow = 0;
static int com_ticNumber = 0;
static int events = 0;
static bool com_shuttingDown = false;
static bool lastTicMsecValid = false;
static bool smoothSlow = false;
static bool stopRequested = false;
static int stopAtNow = 0;
static double lastTicMsec = 0.0;
static std::vector<unsigned> recordedSleeps;

static int Sys_Milliseconds() { return simNow; }
struct Cvar {
    float value = 1.0f;
    bool GetBool() const { return value != 0.0f; }
    float GetFloat() const { return value; }
};
static Cvar com_preciseTic{ 1.0f };
static Cvar com_timescale{ 1.0f };
static std::atomic<float> openQ4_gameTimeScale{ 1.0f };
static bool openQ4_ShouldUseSmoothSingleplayerSlowTime( float ) { return smoothSlow; }

struct idCommonLocal {
    void Async();
    void SingleAsyncTic() { ++com_ticNumber; }
    int GetUserCmdMSec() const { return 16; }
};
static idCommonLocal commonValue;
static idCommonLocal *common = &commonValue;

static constexpr int TRIGGER_EVENT_ONE = 1;
static void Sys_TriggerEvent( int event ) {
    require( event == TRIGGER_EVENT_ONE, "wrong trigger event" );
    ++events;
}
static bool Sys_IsCurrentThreadStopRequested() {
    return stopRequested || ( stopAtNow > 0 && simNow >= stopAtNow );
}
static int TestUsleep( unsigned usec ) {
    require( usec >= 1000u && usec <= 50000u, "async thread sleep out of [1ms, 50ms] bounds" );
    recordedSleeps.push_back( usec );
    simNow += static_cast<int>( usec / 1000u );
    return 0;
}
#define usleep TestUsleep

/* @TIMER_FUNCTIONS@ */
'''

TIMER_MAIN = r'''
static void resetTimer( float scale = 1.0f, bool smooth = false ) {
    simNow = 0;
    com_ticNumber = 0;
    events = 0;
    com_shuttingDown = false;
    lastTicMsecValid = false;
    smoothSlow = smooth;
    stopRequested = false;
    stopAtNow = 0;
    lastTicMsec = 0.0;
    com_preciseTic.value = 1.0f;
    com_timescale.value = scale;
    openQ4_gameTimeScale.store( 1.0f );
    recordedSleeps.clear();
}

int main() {
    try {
        // 1. Linux Sys_AsyncThread over 1000 ms runs a tic every 16 ms with far fewer than 1000 wakes.
        resetTimer();
        stopAtNow = 1000;
        Sys_AsyncThread();
        require( com_ticNumber >= 62 && com_ticNumber <= 63, "async thread drifted off the 16 ms cadence" );
        require( events == com_ticNumber, "wake event count did not match tic count" );
        require( recordedSleeps.size() < 250, "async thread is still polling every millisecond" );

        // 2. com_preciseTic 0 retains the historical 1 ms poll (one tic per wake).
        resetTimer();
        com_preciseTic.value = 0.0f;
        stopAtNow = 20;
        Sys_AsyncThread();
        // The 20th sleep reaches stopAtNow and triggers the post-sleep stop check before Async().
        require( recordedSleeps.size() == 20 && com_ticNumber == 19, "com_preciseTic 0 did not keep 1 ms poll" );
        for ( unsigned us : recordedSleeps ) {
            require( us == 1000u, "com_preciseTic 0 slept longer than 1 ms" );
        }

        // 3. Wrap boundary (Clang UBSan float-cast-overflow regression) and resumption.
        resetTimer();
        lastTicMsecValid = true;
        lastTicMsec = static_cast<double>( INT_MAX - 5 );
        simNow = INT_MIN;
        require( openQ4_GetAsyncThreadSleepMsec() == 1, "wrap boundary did not return 1 ms" );
        common->Async();
        require( com_ticNumber >= 1, "Async() did not recover at wrap boundary" );
        require( openQ4_GetAsyncThreadSleepMsec() == 15, "sleep did not resume after wrap" );

        // 4. Slow timescale cap applied in floating point before int cast (extreme slow & degenerate).
        resetTimer( 1e-30f, false );
        lastTicMsecValid = true;
        lastTicMsec = 1000.0;
        simNow = 1000;
        require( openQ4_GetAsyncThreadSleepMsec() == 50, "extreme slow timescale was not capped before int cast" );
        for ( float bad : { 0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity() } ) {
            resetTimer( bad, false );
            lastTicMsecValid = true;
            lastTicMsec = 1000.0;
            simNow = 1000;
            const int s = openQ4_GetAsyncThreadSleepMsec();
            require( s >= 1 && s <= 50, "degenerate timescale produced out-of-range sleep" );
        }

        std::puts( "posix async thread sleep pacing: PASS" );
        return 0;
    } catch ( const std::exception &e ) {
        std::fprintf( stderr, "FAIL: %s\n", e.what() );
        return 1;
    }
}
'''


def verify_static_wiring() -> None:
    common_h = (ROOT / "src/framework/Common.h").read_text(encoding="utf-8")
    require("int openQ4_GetAsyncThreadSleepMsec( void );" in common_h, "Common.h must declare openQ4_GetAsyncThreadSleepMsec")

    # The worker reads com_preciseTic before entering Async(), even during shutdown.
    common = (ROOT / "src/framework/Common.cpp").read_text(encoding="utf-8")
    shutdown = function_body(common, "void idCommonLocal::Shutdown(")
    require(shutdown.index("Sys_Shutdown();") < shutdown.index("cvarSystem->Shutdown();"),
            "join the async worker before releasing the CVars used for sleep pacing")
    posix = (ROOT / "src/sys/posix/posix_main.cpp").read_text(encoding="utf-8")
    stop = function_body(posix, "void Posix_Shutdown(")
    require("Posix_IsMainThread() && asyncThread.threadHandle != 0" in stop
            and "Sys_DestroyThread( asyncThread );" in stop,
            "normal POSIX shutdown must join the timer on the main thread before process exit")

    for rel in ("src/sys/linux/main.cpp", "src/sys/macos/macos_compat.mm"):
        body = function_body((ROOT / rel).read_text(encoding="utf-8"), "void Sys_AsyncThread(")
        require("usleep( openQ4_GetAsyncThreadSleepMsec() * 1000 );" in body, f"{rel} Sys_AsyncThread must use openQ4_GetAsyncThreadSleepMsec()")

    async_server_cpp = (ROOT / "src/framework/async/AsyncServer.cpp").read_text(encoding="utf-8")
    should_pause = function_body(async_server_cpp, "bool idAsyncServer::ShouldPauseEmptyDedicated(")
    require("gameFrame <= 0" in should_pause or "gameFrame == 0" in should_pause,
            "ShouldPauseEmptyDedicated must run the initial post-load game frame before pausing")
    require("bot_withHumans" in should_pause, "ShouldPauseEmptyDedicated must honour bot_withHumans")
    require("bot_minPlayers" in should_pause, "ShouldPauseEmptyDedicated must still honour bot_minPlayers")

    exec_map_change = function_body(async_server_cpp, "void idAsyncServer::ExecuteMapChange(")
    require("gameFrame = 0;" in exec_map_change,
            "ExecuteMapChange must reset gameFrame = 0 so map changes run their initial frame before pausing")

    network = (ROOT / "src/game/Game_network.cpp").read_text(encoding="utf-8")
    server_allow = function_body(network, "allowReply_t idGameLocal::ServerAllowClient(")
    require('si_pure' in server_allow and '!mpGame.IsPureReady()' in server_allow
            and '#str_107139' in server_allow and 'ALLOW_NOTYET' in server_allow,
            "ServerAllowClient must retain the pure-readiness guard")
    mp_run = function_body((ROOT / "src/game/MultiplayerGame.cpp").read_text(encoding="utf-8"),
                           "void idMultiplayerGame::Run(")
    require("pureReady = true;" in mp_run,
            "idMultiplayerGame::Run must mark pureReady on the server's first game frame")

    bot_cpp = (ROOT / "src/game/bots/Bot.cpp").read_text(encoding="utf-8")
    check_min = function_body(bot_cpp, "void rvBotManager::CheckMinPlayers(")
    require("if ( !bot_enable.GetBool() )" in check_min, "CheckMinPlayers must return early when bot_enable is 0")
    require('cvarSystem->GetCVarBool( "net_serverDedicated" )' in check_min,
            "CheckMinPlayers must distinguish dedicated servers from listen servers")
    require("bot_withHumans.GetBool()" in check_min, "CheckMinPlayers must honour bot_withHumans")
    require("humans == 0" in check_min, "CheckMinPlayers must drain bots when no human is present")
    require("removableBots" in check_min, "CheckMinPlayers must count non-persistent active bots (including unspawned) for dedicated drain and trimming")
    require("!bots[i].IsPersistent()" in check_min, "CheckMinPlayers must exclude persistent bots from automatic removal")
    require("PickBotToRemove( false, true )" in check_min,
            "CheckMinPlayers must drain non-persistent manual and autofill bots (even from live rounds/duels) on an empty dedicated server")
    require("autoFillBots" in check_min, "CheckMinPlayers must keep manual bots on a listen server")
    require("PickBotToRemove( true, true )" in check_min,
            "CheckMinPlayers must drain only autofill bots on a listen server")
    require("RemoveBotAt( PickBotToRemove() );" in check_min, "CheckMinPlayers over-target path must preserve default PickBotToRemove() selection")
    pending_branch = function_body(check_min, "if ( clientConnectionPending[i] )")
    require("humans++" in pending_branch and "players" not in pending_branch and "connected" not in pending_branch,
            "pending connections must only affect bot_withHumans human presence, not players/connected counts")

    pick_remove = function_body(bot_cpp, "int rvBotManager::PickBotToRemove(")
    require("bots[i].IsPersistent()" in pick_remove,
            "PickBotToRemove must never pick persistent bots")

    bot_init = function_body(bot_cpp, "void rvBot::Init(")
    bot_init_fresh = function_body(bot_init, "if ( !rejoining )")
    require("persistent = isPersistent && !isAutoFill;" in bot_init_fresh,
            "rvBot::Init must preserve persistent across map-change rejoins")
    bot_shutdown = function_body(bot_cpp, "void rvBot::Shutdown(")
    require("persistent\t\t= false;" in bot_shutdown or "persistent = false;" in bot_shutdown,
            "rvBot::Shutdown must clear persistent flag")

    syscmds = (ROOT / "src/game/gamesys/SysCmds.cpp").read_text(encoding="utf-8")
    require('"addbot_persistent"' in syscmds and "Cmd_AddBotPersistent_f" in syscmds,
            "SysCmds.cpp must register addbot_persistent")

    require('idCVar g_serverShutdownPending( "g_serverShutdownPending", "0", CVAR_GAME | CVAR_BOOL | CVAR_NOCHEAT | CVAR_ROM,' in network,
            "Game_network.cpp must declare internal g_serverShutdownPending")
    for sig, needle in (
        ("void idGameLocal::ScheduleServerShutdown(", "g_serverShutdownPending.SetBool( true );"),
        ("bool idGameLocal::CancelServerShutdown(", "g_serverShutdownPending.SetBool( false );"),
        ("void idGameLocal::ServerShutdownMapEnded(", "g_serverShutdownPending.SetBool( false );"),
        ("bool idGameLocal::RunServerShutdown(", "g_serverShutdownPending.SetBool( false );"),
    ):
        require(needle in function_body(network, sig), f"{sig} must keep g_serverShutdownPending in sync")


BOT_MIN_PLAYERS_SUPPORT = r'''
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

constexpr int MAX_CLIENTS = 32;
constexpr int BOT_MINPLAYERS_BACKOFF_MSEC = 30000;
constexpr int CMD_EXEC_INSERT = 0;

template <typename T>
T Max( T a, T b ) { return a > b ? a : b; }

struct idStr {
    static int Icmp( const char *a, const char *b ) {
        while ( *a && *b ) {
            const int ca = std::tolower( static_cast<unsigned char>( *a++ ) );
            const int cb = std::tolower( static_cast<unsigned char>( *b++ ) );
            if ( ca != cb ) {
                return ca - cb;
            }
        }
        return std::tolower( static_cast<unsigned char>( *a ) ) -
               std::tolower( static_cast<unsigned char>( *b ) );
    }
};

static const char *va( const char *fmt, ... ) {
    static char buf[ 256 ];
    va_list args;
    va_start( args, fmt );
    std::vsnprintf( buf, sizeof( buf ), fmt, args );
    va_end( args );
    return buf;
}

struct TestCVar {
    int intVal = 0;
    int GetInteger() const { return intVal; }
    bool GetBool() const { return intVal != 0; }
};

static TestCVar bot_enable{ 1 };
static TestCVar bot_minPlayers{ 0 };
static TestCVar bot_withHumans{ 0 };

struct TestCVarSystem {
    std::unordered_map<std::string, int> values;
    void SetInt( const char *name, int v ) { values[ name ] = v; }
    bool GetCVarBool( const char *name ) const {
        auto it = values.find( name );
        return it != values.end() && it->second != 0;
    }
};
static TestCVarSystem cvarStore, *cvarSystem = &cvarStore;

struct idEntity {
    bool isPlayer = false;
    bool IsType( int type ) const { return isPlayer && type == 1; }
};

struct idPlayer : idEntity {
    bool wantSpectate = false;
    idPlayer() { isPlayer = true; }
    static int GetClassType() { return 1; }
};

struct TestServerInfo {
    std::unordered_map<std::string, int> values;
    int GetInt( const char *name ) const {
        auto it = values.find( name );
        return it == values.end() ? 0 : it->second;
    }
};

struct TestGameLocal {
    int time = 0;
    int numClients = MAX_CLIENTS;
    idEntity *entities[ MAX_CLIENTS ]{};
    TestServerInfo serverInfo;
};
static TestGameLocal gameLocal;

static bool remoteHumanAddr[ MAX_CLIENTS ]{};
static bool IsRemoteHumanClientAddress( int clientNum ) {
    return clientNum >= 0 && clientNum < MAX_CLIENTS && remoteHumanAddr[ clientNum ];
}

struct TestBot {
    bool active = false;
    bool autoFill = false;
    bool persistent = false;
    std::string name;
    bool IsActive() const { return active; }
    bool IsAutoFill() const { return active && autoFill; }
    bool IsPersistent() const { return active && persistent; }
    const char *GetName() const { return name.c_str(); }
};

struct PickCall {
    bool autoFillOnly = false;
    bool allowInterruptLive = false;
    int picked = -1;
};

struct rvBotManager;
static rvBotManager *activeMgr = nullptr;

struct TestCmdSystem {
    std::vector<std::string> commands;
    void BufferCommandText( int, const char *text );
};
static TestCmdSystem cmdStore, *cmdSystem = &cmdStore;

struct rvBotManager {
    TestBot bots[ MAX_CLIENTS ]{};
    bool clientConnectionPending[ MAX_CLIENTS ]{};
    int nextMinPlayerCheck = 0;

    int addBotCalls = 0;
    bool addBotSucceeds = true;
    std::vector<PickCall> pickCalls;
    std::vector<int> removedClients;

    bool AddBot( const char *, int, bool, bool ) {
        ++addBotCalls;
        return addBotSucceeds;
    }

    int PickBotToRemove( bool autoFillOnly = false, bool allowInterruptLive = false ) const {
        int picked = -1;
        for ( int i = MAX_CLIENTS - 1; i >= 0; --i ) {
            if ( !bots[ i ].IsActive() || bots[ i ].IsPersistent() ) {
                continue;
            }
            if ( autoFillOnly && !bots[ i ].IsAutoFill() ) {
                continue;
            }
            picked = i;
            break;
        }
        const_cast<rvBotManager *>( this )->pickCalls.push_back( { autoFillOnly, allowInterruptLive, picked } );
        return picked;
    }

    bool RemoveBotAt( int clientNum ) {
        if ( clientNum < 0 || clientNum >= MAX_CLIENTS || !bots[ clientNum ].IsActive() ) {
            return false;
        }
        removedClients.push_back( clientNum );
        bots[ clientNum ].active = false;
        bots[ clientNum ].autoFill = false;
        bots[ clientNum ].persistent = false;
        gameLocal.entities[ clientNum ] = nullptr;
        return true;
    }

    bool RemoveBot( const char *name );
    void RemoveAll( void );
    void CheckMinPlayers( void );
};

void TestCmdSystem::BufferCommandText( int, const char *text ) {
    commands.push_back( text );
    std::istringstream command( text );
    std::string verb;
    int slot = -1;
    if ( activeMgr != nullptr && command >> verb >> slot && verb == "kick" ) {
        activeMgr->RemoveBotAt( slot );
    }
}

/* @CHECK_MIN_PLAYERS@ */
'''

BOT_MIN_PLAYERS_MAIN = r'''
static void check( bool ok, const char *message ) {
    if ( !ok ) {
        throw std::runtime_error( message );
    }
}

struct TestScenario {
    rvBotManager mgr;
    idPlayer playerPool[ MAX_CLIENTS ];

    void reset( bool dedicated, int minPlayers, bool withHumans, bool enable = true ) {
        mgr = rvBotManager{};
        activeMgr = &mgr;
        cmdStore = TestCmdSystem{};
        gameLocal = TestGameLocal{};
        gameLocal.serverInfo.values[ "si_maxPlayers" ] = 8;
        gameLocal.serverInfo.values[ "si_privatePlayers" ] = 0;
        for ( int i = 0; i < MAX_CLIENTS; ++i ) {
            playerPool[ i ] = idPlayer{};
            remoteHumanAddr[ i ] = false;
        }
        cvarStore.SetInt( "net_serverDedicated", dedicated ? 1 : 0 );
        bot_enable.intVal = enable ? 1 : 0;
        bot_minPlayers.intVal = minPlayers;
        bot_withHumans.intVal = withHumans ? 1 : 0;
    }

    void addHuman( int slot, bool spectate = false ) {
        playerPool[ slot ] = idPlayer{};
        playerPool[ slot ].wantSpectate = spectate;
        gameLocal.entities[ slot ] = &playerPool[ slot ];
    }

    void addPendingHuman( int slot, bool validRemote = true ) {
        mgr.clientConnectionPending[ slot ] = true;
        remoteHumanAddr[ slot ] = validRemote;
    }

    void addBot( int slot, bool autoFill, bool spawned = true, bool persistent = false, const char *name = nullptr ) {
        mgr.bots[ slot ].active = true;
        mgr.bots[ slot ].autoFill = autoFill;
        mgr.bots[ slot ].persistent = persistent && !autoFill;
        mgr.bots[ slot ].name = name ? name : ( "Bot" + std::to_string( slot ) );
        if ( spawned ) {
            playerPool[ slot ] = idPlayer{};
            gameLocal.entities[ slot ] = &playerPool[ slot ];
        }
    }

    void step() {
        gameLocal.time = mgr.nextMinPlayerCheck;
        mgr.CheckMinPlayers();
    }
};

int main() {
    try {
        TestScenario s;

        // 1. Dedicated + bot_withHumans 1 + bot_minPlayers 2 + no humans:
        // drains autofill, spawned manual, and unspawned manual bots one per
        // check via PickBotToRemove(false, true), then stops cleanly.
        s.reset( true, 2, true );
        s.addBot( 1, true, true );    // autofill, spawned
        s.addBot( 2, false, true );   // manual addbot, spawned
        s.addBot( 3, false, false );  // manual addbot, not yet spawned
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients.back() == 3 &&
               !s.mgr.pickCalls.back().autoFillOnly && s.mgr.pickCalls.back().allowInterruptLive,
               "dedicated empty drain did not remove unspawned manual bot with PickBotToRemove(false, true)" );
        s.step();
        check( s.mgr.removedClients.size() == 2 && s.mgr.removedClients.back() == 2 &&
               !s.mgr.pickCalls.back().autoFillOnly && s.mgr.pickCalls.back().allowInterruptLive,
               "dedicated empty drain did not remove spawned manual bot" );
        s.step();
        check( s.mgr.removedClients.size() == 3 && s.mgr.removedClients.back() == 1 &&
               !s.mgr.pickCalls.back().autoFillOnly && s.mgr.pickCalls.back().allowInterruptLive,
               "dedicated empty drain did not remove autofill bot" );
        s.step();
        check( s.mgr.removedClients.size() == 3 && s.mgr.addBotCalls == 0,
               "dedicated empty server did not stay idle after draining all bots" );

        // 2. Dedicated + bot_withHumans 1 + bot_minPlayers 0 + no humans:
        // manual addbot bots must still leave even though bot_minPlayers is 0.
        s.reset( true, 0, true );
        s.addBot( 1, false, true );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients[ 0 ] == 1 &&
               !s.mgr.pickCalls.back().autoFillOnly && s.mgr.pickCalls.back().allowInterruptLive &&
               s.mgr.addBotCalls == 0,
               "dedicated empty server with bot_withHumans 1 and bot_minPlayers 0 failed to drain manual bot" );

        // 3. Dedicated + bot_withHumans 1 + bot_minPlayers 0 + human present
        // (playing, spectating, or pending remote): manual bots stay and no autofill runs.
        for ( int mode = 0; mode < 3; ++mode ) {
            s.reset( true, 0, true );
            s.addBot( 1, false, true );
            if ( mode == 0 ) s.addHuman( 0, false );
            else if ( mode == 1 ) s.addHuman( 0, true );
            else s.addPendingHuman( 0, true );
            s.step();
            check( s.mgr.removedClients.empty() && s.mgr.addBotCalls == 0 && s.mgr.bots[ 1 ].IsActive(),
                   "dedicated server with bot_minPlayers 0 altered bots while a human was present" );
        }

        // 4. Dedicated + bot_withHumans 1 + bot_enable 0 + no humans: untouched.
        s.reset( true, 2, true, false );
        s.addBot( 1, false, true );
        s.step();
        check( s.mgr.removedClients.empty() && s.mgr.addBotCalls == 0 && s.mgr.bots[ 1 ].IsActive(),
               "bot_enable 0 modified bots" );

        // 5. Listen server + bot_withHumans 1 + bot_minPlayers 0 (Arena Campaign):
        // manual bots stay even if humans == 0 or humans == 1.
        s.reset( false, 0, true );
        s.addBot( 1, false, true );
        s.step();
        check( s.mgr.removedClients.empty() && s.mgr.addBotCalls == 0 && s.mgr.bots[ 1 ].IsActive(),
               "listen server (Arena Campaign) with bot_minPlayers 0 removed manual bot" );

        // 6. Listen server + bot_withHumans 1 + bot_minPlayers 2 + no humans:
        // drains autofill bots via PickBotToRemove(true, true), keeps manual and persistent bots.
        s.reset( false, 2, true );
        s.addBot( 1, true, true );         // autofill
        s.addBot( 2, false, true );        // manual addbot
        s.addBot( 3, false, true, true );  // persistent
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients[ 0 ] == 1 &&
               s.mgr.pickCalls.back().autoFillOnly && s.mgr.pickCalls.back().allowInterruptLive &&
               s.mgr.bots[ 2 ].IsActive() && s.mgr.bots[ 3 ].IsActive(),
               "listen server empty drain did not restrict removal to autofill bots" );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.addBotCalls == 0 &&
               s.mgr.bots[ 2 ].IsActive() && s.mgr.bots[ 3 ].IsActive(),
               "listen server empty drain removed manual or persistent bot" );

        // 7. Listen server + bot_withHumans 1 + bot_minPlayers 2 + local human:
        // local player counts as human and autofill fills to bot_minPlayers.
        s.reset( false, 2, true );
        s.addHuman( 0, false );
        s.step();
        check( s.mgr.addBotCalls == 1 && s.mgr.removedClients.empty(),
               "listen server with local human did not autofill to bot_minPlayers" );

        // 8. bot_withHumans 0 unchanged (dedicated & listen):
        // (a) bot_minPlayers 0 + manual bot + no humans: untouched.
        s.reset( true, 0, false );
        s.addBot( 1, false, true );
        s.step();
        check( s.mgr.removedClients.empty() && s.mgr.addBotCalls == 0 && s.mgr.bots[ 1 ].IsActive(),
               "bot_withHumans 0 with bot_minPlayers 0 altered manual bot" );
        // (b) bot_minPlayers 2 + no humans: fills with autofill bots.
        s.reset( true, 2, false );
        s.step();
        check( s.mgr.addBotCalls == 1 && s.mgr.removedClients.empty(),
               "bot_withHumans 0 did not autofill an empty dedicated server" );
        // (c) bot_minPlayers 2 over target: removes via default PickBotToRemove(false, false).
        s.reset( true, 2, false );
        s.addBot( 1, true, true );
        s.addBot( 2, true, true );
        s.addBot( 3, false, true );
        s.step();
        check( s.mgr.removedClients.size() == 1 &&
               !s.mgr.pickCalls.back().autoFillOnly && !s.mgr.pickCalls.back().allowInterruptLive,
               "bot_withHumans 0 over-target removal did not use default PickBotToRemove()" );

        // 9. Occupied server with bot_withHumans 1 + bot_minPlayers 2:
        // (a) Over-target uses default PickBotToRemove(false, false).
        s.reset( true, 2, true );
        s.addHuman( 0, false );
        s.addBot( 1, true, true );
        s.addBot( 2, true, true );
        s.step();
        check( s.mgr.removedClients.size() == 1 &&
               !s.mgr.pickCalls.back().autoFillOnly && !s.mgr.pickCalls.back().allowInterruptLive,
               "occupied server over-target removal did not use default PickBotToRemove()" );
        // (b) Human spectator counts as human (no drain) but not as playing toward wanted.
        s.reset( true, 2, true );
        s.addHuman( 0, true );
        s.addBot( 1, true, true );
        s.step();
        check( s.mgr.addBotCalls == 1 && s.mgr.removedClients.empty(),
               "human spectator did not keep bot_withHumans active while filling to bot_minPlayers" );
        // (c) Pending remote human prevents drain and does not count as players/connected.
        s.reset( true, 2, true );
        s.addPendingHuman( 0, true );
        s.addBot( 1, true, true );
        s.step();
        check( s.mgr.addBotCalls == 1 && s.mgr.removedClients.empty(),
               "pending remote human did not keep bot_withHumans active without altering players/connected" );

        // 10. Dedicated + bot_withHumans 1 + bot_minPlayers 2 + no humans:
        // autofill and normal addbot bots drain, persistent bots stay, and drain
        // stops cleanly once only persistent bots remain.
        s.reset( true, 2, true );
        s.addBot( 1, true, true, false, "AutoBot" );
        s.addBot( 2, false, true, false, "NormalBot" );
        s.addBot( 3, false, true, true, "Anchor" );
        s.addBot( 4, false, false, true, "AnchorPending" );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients.back() == 2 &&
               s.mgr.bots[ 3 ].IsActive() && s.mgr.bots[ 4 ].IsActive(),
               "dedicated empty drain did not remove normal addbot bot while preserving persistent bots" );
        s.step();
        check( s.mgr.removedClients.size() == 2 && s.mgr.removedClients.back() == 1 &&
               s.mgr.bots[ 3 ].IsActive() && s.mgr.bots[ 4 ].IsActive(),
               "dedicated empty drain did not remove autofill bot while preserving persistent bots" );
        const size_t picksAfterNonPersistentDrain = s.mgr.pickCalls.size();
        s.step();
        check( s.mgr.removedClients.size() == 2 &&
               s.mgr.pickCalls.size() == picksAfterNonPersistentDrain &&
               s.mgr.bots[ 3 ].IsActive() && s.mgr.bots[ 4 ].IsActive() &&
               s.mgr.addBotCalls == 0,
               "dedicated empty drain did not stop once only persistent bots remained" );

        // 11. Dedicated + bot_withHumans 1 + bot_minPlayers 0 + no humans:
        // normal addbot drains while persistent bot stays.
        s.reset( true, 0, true );
        s.addBot( 1, false, true, false, "NormalBot" );
        s.addBot( 2, false, true, true, "Anchor" );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients[ 0 ] == 1 &&
               s.mgr.bots[ 2 ].IsActive(),
               "dedicated bot_minPlayers 0 drain did not remove normal bot while preserving persistent bot" );
        const size_t picksAfterMinZeroDrain = s.mgr.pickCalls.size();
        s.step();
        check( s.mgr.removedClients.size() == 1 &&
               s.mgr.pickCalls.size() == picksAfterMinZeroDrain &&
               s.mgr.bots[ 2 ].IsActive(),
               "dedicated bot_minPlayers 0 drain touched remaining persistent bot" );

        // 12. Persistent bots count as players toward bot_minPlayers so autofill
        // does not add extra bots on top of them beyond the target.
        s.reset( true, 2, true );
        s.addHuman( 0, false );
        s.addBot( 1, false, true, true, "Anchor" );
        s.step();
        check( s.mgr.addBotCalls == 0 && s.mgr.removedClients.empty(),
               "autofill added extra bot on top of human + persistent bot meeting bot_minPlayers" );
        s.reset( true, 2, false );
        s.addBot( 1, false, true, true, "Anchor1" );
        s.addBot( 2, false, true, true, "Anchor2" );
        s.step();
        check( s.mgr.addBotCalls == 0 && s.mgr.removedClients.empty(),
               "bot_withHumans 0 added extra bot on top of persistent bots meeting bot_minPlayers" );
        s.reset( true, 3, true );
        s.addHuman( 0, false );
        s.addBot( 1, false, true, true, "Anchor" );
        s.step();
        check( s.mgr.addBotCalls == 1 && s.mgr.removedClients.empty(),
               "autofill did not top up above human + persistent bot when below bot_minPlayers" );

        // 13. Persistent bots survive automatic over-target trimming (players > wanted
        // and connected > maxAutoFill) under both bot_withHumans 1 and bot_withHumans 0,
        // while non-persistent bots are trimmed first.
        // (a) bot_withHumans 1, players > wanted, only persistent bots: untouched.
        s.reset( true, 2, true );
        s.addHuman( 0, false );
        s.addBot( 1, false, true, true, "Anchor1" );
        s.addBot( 2, false, true, true, "Anchor2" );
        s.step();
        check( s.mgr.removedClients.empty() && s.mgr.pickCalls.empty() &&
               s.mgr.bots[ 1 ].IsActive() && s.mgr.bots[ 2 ].IsActive(),
               "over-target trimming (bot_withHumans 1) removed persistent bots" );
        // (b) bot_withHumans 1, players > wanted, normal + persistent: trims normal only.
        s.reset( true, 2, true );
        s.addHuman( 0, false );
        s.addBot( 1, false, true, false, "NormalBot" );
        s.addBot( 2, false, true, true, "Anchor" );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients[ 0 ] == 1 &&
               s.mgr.bots[ 2 ].IsActive(),
               "over-target trimming did not remove normal bot while preserving persistent bot" );
        // (c) bot_withHumans 0, players > wanted, only persistent bots: untouched.
        s.reset( true, 2, false );
        s.addBot( 1, false, true, true, "Anchor1" );
        s.addBot( 2, false, true, true, "Anchor2" );
        s.addBot( 3, false, true, true, "Anchor3" );
        s.step();
        check( s.mgr.removedClients.empty() && s.mgr.pickCalls.empty() &&
               s.mgr.bots[ 1 ].IsActive() && s.mgr.bots[ 2 ].IsActive() && s.mgr.bots[ 3 ].IsActive(),
               "over-target trimming (bot_withHumans 0) removed persistent bots" );
        // (d) bot_withHumans 0, players > wanted, autofill + persistent: trims autofill only.
        s.reset( true, 2, false );
        s.addBot( 1, true, true, false, "AutoBot" );
        s.addBot( 2, false, true, true, "Anchor1" );
        s.addBot( 3, false, true, true, "Anchor2" );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients[ 0 ] == 1 &&
               s.mgr.bots[ 2 ].IsActive() && s.mgr.bots[ 3 ].IsActive(),
               "over-target trimming (bot_withHumans 0) did not trim autofill while preserving persistent bots" );
        // (e) connected > maxAutoFill (si_maxPlayers 4 -> maxAutoFill 3): persistent
        // bots survive, while a non-persistent bot is trimmed.
        s.reset( true, 4, true );
        gameLocal.serverInfo.values[ "si_maxPlayers" ] = 4;
        s.addHuman( 0, false );
        s.addBot( 1, false, true, true, "Anchor1" );
        s.addBot( 2, false, true, true, "Anchor2" );
        s.addBot( 3, false, true, true, "Anchor3" );
        s.step();
        check( s.mgr.removedClients.empty() && s.mgr.pickCalls.empty() &&
               s.mgr.bots[ 1 ].IsActive() && s.mgr.bots[ 2 ].IsActive() && s.mgr.bots[ 3 ].IsActive(),
               "connected > maxAutoFill trimming removed persistent bots" );
        s.reset( true, 4, true );
        gameLocal.serverInfo.values[ "si_maxPlayers" ] = 4;
        s.addHuman( 0, false );
        s.addBot( 1, false, true, false, "NormalBot" );
        s.addBot( 2, false, true, true, "Anchor1" );
        s.addBot( 3, false, true, true, "Anchor2" );
        s.step();
        check( s.mgr.removedClients.size() == 1 && s.mgr.removedClients[ 0 ] == 1 &&
               s.mgr.bots[ 2 ].IsActive() && s.mgr.bots[ 3 ].IsActive(),
               "connected > maxAutoFill trimming did not remove normal bot while preserving persistent bots" );

        // 14. Admin removebot and kickbots can remove persistent bots:
        // (a) removebot without a name prefers non-persistent bots first, then removes persistent.
        s.reset( true, 0, true );
        s.addBot( 1, false, true, false, "NormalBot" );
        s.addBot( 2, false, true, true, "Anchor" );
        check( s.mgr.RemoveBot( nullptr ) && s.mgr.removedClients.size() == 1 &&
               s.mgr.removedClients[ 0 ] == 1 && s.mgr.bots[ 2 ].IsActive(),
               "removebot without a name did not prefer non-persistent bot first" );
        check( s.mgr.RemoveBot( nullptr ) && s.mgr.removedClients.size() == 2 &&
               s.mgr.removedClients[ 1 ] == 2 && !s.mgr.bots[ 2 ].IsActive(),
               "removebot without a name could not remove remaining persistent bot" );
        check( !s.mgr.RemoveBot( nullptr ), "removebot succeeded when no bots remained" );
        // (b) removebot by name removes a persistent bot even when non-persistent bots exist.
        s.reset( true, 0, true );
        s.addBot( 1, false, true, false, "NormalBot" );
        s.addBot( 2, false, true, true, "Anchor" );
        check( s.mgr.RemoveBot( "anchor" ) && s.mgr.removedClients.size() == 1 &&
               s.mgr.removedClients[ 0 ] == 2 && !s.mgr.bots[ 2 ].IsActive() &&
               s.mgr.bots[ 1 ].IsActive(),
               "removebot <name> could not remove a named persistent bot" );
        // (c) kickbots (RemoveAll) removes both non-persistent and persistent bots.
        s.reset( true, 0, true );
        s.addBot( 1, true, true, false, "AutoBot" );
        s.addBot( 2, false, true, false, "NormalBot" );
        s.addBot( 3, false, true, true, "Anchor" );
        s.mgr.RemoveAll();
        check( !s.mgr.bots[ 1 ].IsActive() && !s.mgr.bots[ 2 ].IsActive() && !s.mgr.bots[ 3 ].IsActive() &&
               s.mgr.removedClients.size() == 3,
               "kickbots (RemoveAll) did not remove persistent bots" );

        std::puts( "bot_withHumans CheckMinPlayers contract: PASS" );
        return 0;
    } catch ( const std::exception &e ) {
        std::fprintf( stderr, "FAIL: %s\n", e.what() );
        return 1;
    }
}
'''


def build_bot_min_players_source() -> str:
    bot_cpp = (ROOT / "src/game/bots/Bot.cpp").read_text(encoding="utf-8")
    extracted = "\n\n".join((
        function_body(bot_cpp, "bool rvBotManager::RemoveBot("),
        function_body(bot_cpp, "void rvBotManager::RemoveAll("),
        function_body(bot_cpp, "void rvBotManager::CheckMinPlayers("),
    ))
    return BOT_MIN_PLAYERS_SUPPORT.replace("/* @CHECK_MIN_PLAYERS@ */", extracted) + BOT_MIN_PLAYERS_MAIN


def build_server_source() -> str:
    server = (ROOT / "src/framework/async/AsyncServer.cpp").read_text(encoding="utf-8")
    idle_const = re.search(r"^const int DEDICATED_IDLE_PACKET_MSEC\s*=\s*\d+;", server, re.M)
    require(idle_const is not None, "Missing DEDICATED_IDLE_PACKET_MSEC in AsyncServer.cpp")
    elapsed_fn = function_body(server, "static ID_INLINE std::uint32_t AsyncServer_Elapsed(")
    snapshot_interval = function_body(server, "static int AsyncServer_SnapshotFrameInterval(")
    should_pause = function_body(server, "bool idAsyncServer::ShouldPauseEmptyDedicated(")
    run_frame = function_body(server, "void idAsyncServer::RunFrame(")
    return (
        SERVER_SUPPORT
        .replace("/* @SERVER_CONST_AND_HELPERS@ */", idle_const.group(0) + "\n\n" + elapsed_fn + "\n\n" + snapshot_interval)
        .replace("/* @SERVER_METHODS@ */", should_pause + "\n\n" + run_frame)
        + SERVER_MAIN
    )


def build_timer_source() -> str:
    common_cpp = (ROOT / "src/framework/Common.cpp").read_text(encoding="utf-8")
    linux_main = (ROOT / "src/sys/linux/main.cpp").read_text(encoding="utf-8")
    funcs = "\n\n".join((
        function_body(common_cpp, "void idCommonLocal::Async("),
        function_body(common_cpp, "int openQ4_GetAsyncThreadSleepMsec("),
        function_body(linux_main, "void Sys_AsyncThread("),
    ))
    return (
        TIMER_SUPPORT
        .replace("/* @TIMER_FUNCTIONS@ */", funcs)
        + TIMER_MAIN
    )


def run_cpp(compiler: str, directory: Path, name: str, source: str) -> None:
    cpp = directory / f"{name}.cpp"
    exe = directory / f"{name}.exe"
    cpp.write_text(source, encoding="utf-8")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)], check=True, timeout=60)
    subprocess.run([str(exe)], check=True, timeout=30)
    if sys.platform != "win32":
        ub_exe = directory / f"{name}_ubsan.exe"
        probe = subprocess.run(
            [compiler, "-std=c++17", "-fsanitize=undefined", "-fno-sanitize-recover=all", str(cpp), "-o", str(ub_exe)],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if probe.returncode == 0:
            subprocess.run([str(ub_exe)], check=True, timeout=30)


def main() -> int:
    verify_static_wiring()
    compiler = next((p for name in ("clang++", "g++", "c++") if (p := shutil.which(name))), None)
    if compiler is None:
        raise RuntimeError("a C++17 compiler is required")
    temp = ROOT / ".tmp"
    temp.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="dedicated-idle-", dir=temp) as directory:
        path = Path(directory)
        run_cpp(compiler, path, "server_idle", build_server_source())
        run_cpp(compiler, path, "async_timer", build_timer_source())
        run_cpp(compiler, path, "bot_min_players", build_bot_min_players_source())
    print("async_dedicated_idle_contract: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

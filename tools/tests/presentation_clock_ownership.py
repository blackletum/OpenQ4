#!/usr/bin/env python3
"""Execute production scheduler methods and SP/MP/network timestamp boundaries."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from filesystem_case_segments import function_body

ROOT = Path(__file__).resolve().parents[2]


def definition(text, name):
    match = re.search(r'\b(?:int|float)\s+' + re.escape(name) + r'\([^;{}]*\)\s*const\s*\{', text)
    if not match:
        raise RuntimeError('Missing production clock definition: ' + name)
    start = text.index('{', match.start())
    depth = 1
    end = start + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[match.start():end]


def main():
    compiler = next((shutil.which(c) for c in ('clang++', 'g++', 'c++') if shutil.which(c)), None)
    if not compiler:
        raise RuntimeError('Executable clock coverage requires a C++ compiler')
    header = (ROOT / 'src/framework/Common.h').read_text(encoding='utf-8')
    common = (ROOT / 'src/framework/Common.cpp').read_text(encoding='utf-8')
    usercmd = (ROOT / 'src/framework/UsercmdGen.h').read_text(encoding='utf-8')
    constants = '\n'.join(re.findall(r'const int USERCMD_(?:HZ|MSEC)\s*=.*?;', usercmd))
    assert len(constants.splitlines()) == 2
    methods = '\n'.join(definition(header, name) for name in (
        'GetTicTime', 'GetTicsForMsecFloor', 'GetTicsForMsecCeil'))
    methods += '\n' + '\n'.join(definition(common, 'idCommonLocal::' + name).replace('idCommonLocal::', '')
                                 for name in ('GetUserCmdHz', 'GetUserCmdMSec'))
    # One game module serves game_sp and game_mp, so both modes run the same
    # frame step in idGameLocal::RunFrame. Execute it, with the multiplayer
    # frame-counter resync gated on isMultiplayer, on a campaign map (the
    # session passes serverGameFrame 0) and on a network map (the async server
    # passes its own frame, then stamps gameTime for the next one).
    game = (ROOT / 'src/game/Game_local.cpp').read_text(encoding='utf-8')
    server = (ROOT / 'src/framework/async/AsyncServer.cpp').read_text(encoding='utf-8')
    run_frame = game[game.index('gameReturn_t idGameLocal::RunFrame('):]
    run_frame = run_frame[run_frame.index('} else do {'):]
    frame_step = re.match(r'\} else do \{\s*(previousTime = time;.*?msec = time - previousTime;)', run_frame, re.S).group(1)
    assert re.search(r'const int frameMsec = GetMSec\(\);\s*time \+= frameMsec;', frame_step), 'the frame step moved'
    assert 'if ( isMultiplayer && serverGameFrame != framenum ) {' in frame_step, 'the frame resync lost its mode gate'
    # Campaign weapons, movement and scripts wait on game time, so a scheduler tic
    # has to last exactly the game time it advances: 1000/60 ms apart ran the
    # campaign 4% slow (#315). Execute the production scheduler against a
    # millisecond clock, with the campaign frame step on every tic it emits.
    asynchronous = function_body(common, 'void idCommonLocal::Async(')
    campaign_rate = function_body(game, 'double idGameLocal::GetTicRate(')
    network_step = re.search(r'gameTime = gameFrame \* common->GetUserCmdMSec\(\);', server).group()
    # A network game is drawn on the time its own frames are due at. Execute what a
    # listen host and a client report of it, and which of the two is asked.
    read = lambda path: (ROOT / path).read_text(encoding='utf-8')
    network_time = '\n'.join((
        function_body(server, 'double idAsyncServer::PresentationGameTime('),
        function_body(read('src/framework/async/AsyncClient.cpp'), 'double idAsyncClient::PresentationGameTime('),
        function_body(read('src/framework/async/NetworkSystem.cpp'), 'bool idNetworkSystem::PresentationGameTime(')))
    source = r'''
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
CHECK_CONSTANTS
struct Cvar { float value; bool GetBool() const { return value!=0; } float GetFloat() const { return value; } };
static Cvar com_preciseTic{1}, com_timescale{1};
static std::atomic<float> openQ4_gameTimeScale{1};
static bool com_shuttingDown=false, lastTicMsecValid=false;
static double lastTicMsec=0;
static int now=0, com_ticNumber=0;
static int Sys_Milliseconds() { return now; }
static bool openQ4_ShouldUseSmoothSingleplayerSlowTime( float scale ) { return scale<0.999f; }
struct idCommonLocal { CHECK_METHODS
  void Async(); void SingleAsyncTic() { ++com_ticNumber; }
  int warnings=0; template<class... A> void Warning(const char*, A...) { ++warnings; } };
static idCommonLocal owner; static idCommonLocal *common=&owner;
ASYNC_BODY
struct gameReturn_t { int sessionCommand; };
struct Game { int time=0, previousTime=0, msec=0, framenum=0, step=16; bool isMultiplayer=false;
  int GetMSec() const { return step; }
  gameReturn_t Frame(int serverGameFrame) { gameReturn_t ret{1}; FRAME_STEP return ret; }
  double GetTicRate() const; };
#define idGameLocal Game
TIC_RATE
#undef idGameLocal
// Real milliseconds between shots of a weapon that waits delay ms of game time,
// as rvWeapon does: nextAttackTime = time + delay, tested once a tic.
static double ShotInterval(int delay, int intervals) {
  Game game; int first=-1, last=0, shots=0, next=0;
  now=1000; com_ticNumber=0; lastTicMsecValid=false; owner.Async();
  for(int seen=com_ticNumber; shots<=intervals; ++now) {
    owner.Async();
    for(; seen<com_ticNumber; ++seen) {
      game.Frame(0);
      if(game.time>=next && shots<=intervals) { next=game.time+delay; last=now; if(first<0) first=now; ++shots; }
    }
  }
  return double(last-first)/intervals;
}
struct NetworkGame { int gameFrame=0, gameTimeResidual=0, clientPredictTime=0, realTime=0; bool active=false;
  bool IsActive() const { return active; } bool IsPlaying() const { return active; }
  // UpdateTime and the frame loop of either RunFrame, on whole milliseconds.
  void Pass(int now) { gameTimeResidual+=now-realTime; realTime=now;
    while(gameTimeResidual+clientPredictTime>=16) { ++gameFrame; gameTimeResidual-=16; } } };
struct idAsyncServer : NetworkGame { double PresentationGameTime(double) const; };
struct idAsyncClient : NetworkGame { double PresentationGameTime(double) const; };
struct idAsyncNetwork { static NetworkGame multiViewDemo; static idAsyncServer server; static idAsyncClient client; };
NetworkGame idAsyncNetwork::multiViewDemo; idAsyncServer idAsyncNetwork::server; idAsyncClient idAsyncNetwork::client;
struct idNetworkSystem { bool PresentationGameTime(double, double&) const; };
NETWORK_TIME
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while(0)
int main() {
  Game sp,mp; mp.isMultiplayer=true;
  CHECK(owner.GetUserCmdMSec()==16 && owner.GetUserCmdHz()==60);
  for(int gameFrame=1;gameFrame<=1000000;++gameFrame) {
    CHECK(sp.Frame(0).sessionCommand==1 && mp.Frame(gameFrame-1).sessionCommand==1);
    int gameTime; NETWORK_STEP
    CHECK(gameTime==sp.time && gameTime==mp.time && gameTime==gameFrame*16);
    CHECK(sp.msec==16 && mp.msec==16 && sp.framenum==gameFrame && mp.framenum==gameFrame);
  }
  CHECK(owner.warnings==0);
  // The scheduler keeps the campaign on real time: a minute of either is a
  // minute of the other, at the display's com_frameTime too.
  { Game campaign; now=0; com_ticNumber=0; lastTicMsecValid=false; owner.Async();
    const int start=com_ticNumber;
    for(now=1;now<=60000;++now) owner.Async();
    CHECK(com_ticNumber-start==3750);
    for(int tic=start;tic<com_ticNumber;++tic) campaign.Frame(0);
    CHECK(campaign.time==60000 && owner.GetTicTime(com_ticNumber-start)==60000); }
  CHECK(owner.GetTicTime(-1)==0 && owner.GetTicTime(0)==0 && owner.GetTicTime(1)==16);
  CHECK(owner.GetTicTime(134217727)==2147483632);
  for(int msec=-5;msec<2000;++msec) {
    const int floor=owner.GetTicsForMsecFloor(msec), ceil=owner.GetTicsForMsecCeil(msec);
    if(msec<=0) { CHECK(floor==0 && ceil==0); continue; }
    CHECK(floor*16<=msec && (floor+1)*16>msec && ceil*16>=msec && (ceil-1)*16<msec);
  }
  CHECK(owner.GetTicsForMsecCeil(2147483647)==134217728);
  CHECK(sp.GetTicRate()==62.5 && mp.GetTicRate()==62.5);
  // Retail Quake 4: 20 machinegun intervals (fireRate .1) in 2.24 s, 39 rounds
  // in 4.37 s, a nail (.16) every 160 ms, the hover tank's machinegun as the
  // hand-held one.
  CHECK(ShotInterval(100,20)*20==2240 && ShotInterval(100,39)*39==4368 && ShotInterval(160,20)==160);
  // A campaign tic follows its (slow-motion) step and never resyncs to the
  // serverGameFrame the session leaves at 0.
  sp.step=8; const int before=sp.time; sp.Frame(0); CHECK(sp.time==before+8 && sp.msec==8 && owner.warnings==0);
  // Network play keeps game_mp's resync: a lagging game catches up to the
  // server's frame, and a game ahead of it waits without advancing.
  Game behind; behind.isMultiplayer=true;
  CHECK(behind.Frame(3).sessionCommand==1 && behind.framenum==4 && behind.time==64 && behind.msec==64 && owner.warnings==1);
  Game ahead; ahead.isMultiplayer=true; ahead.framenum=5; ahead.time=80;
  CHECK(ahead.Frame(2).sessionCommand==0 && ahead.framenum==5 && ahead.time==80 && owner.warnings==2);
  // The time a network game is drawn at runs with real time to the fraction of a
  // millisecond, whatever the passes of its millisecond clock do, and a client's moves
  // by what the server steers it.
  { idAsyncServer &host=idAsyncNetwork::server; idAsyncClient &client=idAsyncNetwork::client; idNetworkSystem system;
    double drawn=-1; CHECK(!system.PresentationGameTime(0,drawn) && drawn==-1);
    host.realTime=client.realTime=5000; client.gameFrame=100; client.clientPredictTime=7;
    int now=5000; double previous=-1;
    for(int pass=0;pass<200000;++pass) {
      now+=1+(pass*7919)%23; host.Pass(now); client.Pass(now);
      const double at=now+(pass%64)/64.0, own=host.PresentationGameTime(at);
      CHECK(own==at-5000 && client.PresentationGameTime(at)==at-5000+1607 && own>=previous); previous=own;
      CHECK(own>=host.gameFrame*16 && own<(host.gameFrame+1)*16+1);
    }
    client.clientPredictTime-=2; CHECK(client.PresentationGameTime(now)==now-5000+1605);
    client.active=true; CHECK(system.PresentationGameTime(now,drawn) && drawn==client.PresentationGameTime(now));
    host.active=true; CHECK(system.PresentationGameTime(now,drawn) && drawn==host.PresentationGameTime(now));
    // A recording has no server and no schedule: its pictures show whole tics.
    idAsyncNetwork::multiViewDemo.active=true; CHECK(!system.PresentationGameTime(now,drawn)); }
  std::puts("production scheduler/SP/MP/network clocks: one million ticks agree; campaign tics keep real time");
}
'''
    for marker, value in [('CHECK_CONSTANTS', constants), ('CHECK_METHODS', methods),
                          ('FRAME_STEP', frame_step), ('NETWORK_STEP', network_step),
                          ('ASYNC_BODY', asynchronous), ('TIC_RATE', campaign_rate),
                          ('NETWORK_TIME', network_time)]:
        source = source.replace(marker, value)
    temporary = ROOT / '.tmp/clock-ownership'
    temporary.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=temporary) as directory:
        path = Path(directory)
        (path / 'clock.cpp').write_text(source, encoding='utf-8')
        executable = path / 'clock.exe'
        subprocess.run([compiler, '-std=c++17', '-O2', str(path / 'clock.cpp'), '-o', str(executable)],
                       cwd=ROOT, check=True)
        subprocess.run([str(executable)], cwd=ROOT, check=True)


if __name__ == '__main__':
    main()

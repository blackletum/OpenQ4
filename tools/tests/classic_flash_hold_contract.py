#!/usr/bin/env python3
"""A weapon that flashes on every tic holds one light instead of a pile (#344).

The Lightning Gun raises its muzzle flash on every game tic while the beam burns.
Each classic flash lives 100 ms, so six or seven shadowed lights lay on one spot.
One held light now stands for them. The test compiles the production flash pool
(ClassicLights.cpp) against small doubles, fires the same tics once with a light
per flash, as before, and once with the weapon's id, and checks that:

* a burst takes one light with one handle, as bright and as wide as the pile was
  while it builds up, burns and fades, and unchanged between tics;
* the radius drawn for the first flash does not make the whole burst brighter or
  darker than the pile, whose flashes each drew their own;
* a tic raised twice or predicted again, a pause, slow motion and a frame that
  runs several tics neither brighten nor restart it;
* a clock that skips tics, a weapon that leaves two tics between shots, another
  weapon and another player get a flash of their own, as before;
* the weapon's authored flash learns whether the classic one casts shadows, also
  on a tic a client predicts again, so only one of the two does;
* the shadow id follows the weapon, and neither a new map, a loaded save nor a
  rewound recording leaves a light behind.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
from pathlib import Path

from filesystem_case_segments import function_body

ROOT = Path(__file__).resolve().parents[2]
CLASSIC = "src/game/ClassicLights.cpp"

DOUBLES = r'''
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while(0)
typedef int qhandle_t;
enum { SHADERPARM_RED, SHADERPARM_GREEN, SHADERPARM_BLUE, SHADERPARM_ALPHA, SHADERPARM_TIMEOFFSET, PARMS };
static const float DEFAULT_LIGHT_DETAIL_LEVEL = 10.0f;
#define MS2SEC( t ) ( ( t ) * 0.001f )
template<class T> T Min( T a, T b ) { return a < b ? a : b; }
template<class T> T Max( T a, T b ) { return a > b ? a : b; }
template<class T> T Square( T a ) { return a * a; }
struct idVec3 { float x, y, z; idVec3() = default; idVec3( float a, float b, float c ) : x( a ), y( b ), z( c ) {}
  void Set( float a, float b, float c ) { x = a; y = b; z = c; }
  float LengthSqr() const { return x * x + y * y + z * z; } float &operator[]( int i ) { return ( &x )[ i ]; }
  bool operator==( const idVec3 &o ) const { return x == o.x && y == o.y && z == o.z; }
  idVec3 operator-( const idVec3 &o ) const { return idVec3( x - o.x, y - o.y, z - o.z ); }
  idVec3 operator+( const idVec3 &o ) const { return idVec3( x + o.x, y + o.y, z + o.z ); } };
struct idVec4 { float x, y, z, w; };
typedef int idMat3; static const idMat3 mat3_identity = 1;
struct idBounds { idBounds( const idVec3 &, const idVec3 & ) {} };
struct idMath { static float ClampFloat( float lo, float hi, float v ) { return v < lo ? lo : ( v > hi ? hi : v ); } };
static std::function<float()> draw = [] { return 0.5f; };	// the middle of the jitter, unless a check draws its own
struct idRandom { explicit idRandom( int ) {} float RandomFloat() { return draw(); } };
struct idMaterial {};
struct idDict { idVec4 color{ 0.5f, 0.8f, 1.0f, 0.0f }; float radius = 200.0f;
  void GetVec4( const char *, const char *, idVec4 &out ) const { out = color; }
  float GetFloat( const char *, const char * ) const { return radius; } };
struct renderLight_t { const idMaterial *shader; bool pointLight, noShadows; idVec3 origin, lightRadius; idMat3 axis;
  float detailLevel, shaderParms[ PARMS ]; int lightId; };
struct renderEntity_t { void *hModel; bool noShadow; int suppressShadowInLightID; };
struct idPhysics { idVec3 GetOrigin() const { return idVec3( 0, 0, 0 ); } };
struct idEntity { renderEntity_t re{}; idPhysics physics; renderEntity_t *GetRenderEntity() { return &re; }
  idPhysics *GetPhysics() { return &physics; } int GetInstance() const { return 0; } void UpdateVisuals() {} bool IsType( int ) const { return false; } };
struct idStaticEntity { static int GetClassType() { return 0; } };
struct idPlayer : idEntity {};
template<class T> struct idEntityPtr { T *e; T *GetEntity() const { return e; } idEntityPtr &operator=( T *p ) { e = p; return *this; } };
struct Cvar { bool on = true; bool GetBool() const { return on; } } g_classicDynamicLights;
struct Common { int GetUserCmdMSec() const { return 16; } } commonLocal, *common = &commonLocal;
struct World { std::map<int, renderLight_t> lights; int next = 0, added = 0, freed = 0, reshaped = 0;
  int AddLightDef( const renderLight_t *l ) { lights[ next ] = *l; ++added; return next++; }
  void UpdateLightDef( int h, const renderLight_t *l ) { CHECK( lights.count( h ) );
    reshaped += !( lights[ h ].origin == l->origin && lights[ h ].lightRadius == l->lightRadius ); lights[ h ] = *l; }
  void FreeLightDef( int h ) { CHECK( lights.erase( h ) == 1 ); ++freed; } };
static World *gameRenderWorld;
struct Game { int time = 0, msec = 16, drawn = 0; bool isNewFrame = true, isListenServer = false; idPlayer player;
  idEntity *world = nullptr, *currentThinkingEntity = nullptr;
  int GetMSec() const { return msec; } int GetPresentationTimeMsec() const { return drawn; }
  idPlayer *GetLocalPlayer() { return &player; }
  int EntitiesTouchingBounds( idEntity *, const idBounds &, int, idEntity **, int ) { return 0; } } gameLocal;
static bool G_ClassicLightsEnabled() { return g_classicDynamicLights.GetBool() && gameRenderWorld; }
static float G_ClassicLightScale() { return 1.0f; }
static const idMaterial *G_ClassicLightMaterial( const char * ) { static idMaterial round; return &round; }
static const float classicMuzzleColor[ 3 ] = { 1.0f, 0.8f, 0.4f };
'''

MAIN = r'''
typedef std::vector<renderLight_t> Lights;
struct Run {									// one weapon's flash, a fresh pool and world each
  World world; int source; idDict def; idVec3 muzzle{ 10, 20, 30 }; int shadowId = 100;
  explicit Run( int s, int time = 1600 ) : source( s ) { G_FreeClassicLights(); gameRenderWorld = &world;
    gameLocal.time = gameLocal.drawn = time; gameLocal.msec = 16; gameLocal.isNewFrame = true; }
  ~Run() { G_FreeClassicLights(); CHECK( world.lights.empty() && world.added == world.freed ); gameRenderWorld = nullptr; }
  void Raise() { G_ClassicMuzzleFlash( def, muzzle, shadowId, shadowId != 0, source ); }
  Lights Draw( int offset ) { gameLocal.drawn = gameLocal.time + offset; G_UpdateClassicLights();
    Lights out; for ( auto &l : world.lights ) out.push_back( l.second ); return out; }
  void Tic( bool fire ) { gameLocal.time += gameLocal.msec; if ( fire ) Raise(); }
};
static bool Same( const renderLight_t &a, const renderLight_t &b ) { return a.origin == b.origin && a.lightRadius == b.lightRadius
  && a.lightId == b.lightId && a.noShadows == b.noShadows && std::equal( a.shaderParms, a.shaderParms + PARMS, b.shaderParms ); }
static float Bright( const Lights &l ) { float s = 0; for ( auto &x : l ) s += x.shaderParms[ SHADERPARM_BLUE ]; return s; }
// what a wall this far from the muzzle receives
static float Wall( const Lights &l, float d ) { float s = 0; for ( auto &x : l ) s += x.shaderParms[ SHADERPARM_BLUE ] * Square( Max( 0.0f, 1.0f - d / x.lightRadius.x ) ); return s; }

int main() {
  const int gun = G_NewClassicFlashSource();
  CHECK( gun != 0 );
  const float distances[] = { 0.0f, 60.0f, 120.0f, 180.0f };

  // 1. The same bursts with a light per flash (source 0, as before) and held.
  // Every value is the mean over a tic: the pile ripples within one, the held light does not.
  float worst = 0.0f;
  for ( int burst : { 1, 2, 3, 5, 8, 40 } ) for ( float d : distances ) {
    std::vector<float> mean[ 2 ]; size_t most[ 2 ] = { 0, 0 }; int added[ 2 ];
    for ( int held = 0; held < 2; ++held ) {
      Run run( held ? gun : 0 );
      for ( int tic = 0; tic < burst + 8; ++tic ) {
        run.Tic( tic < burst );
        float sum = 0.0f;
        for ( int offset = 0; offset < 16; ++offset ) { const Lights l = run.Draw( offset ); most[ held ] = Max( most[ held ], l.size() ); sum += Wall( l, d ); }
        mean[ held ].push_back( sum / 16.0f );
      }
      added[ held ] = run.world.added;
      CHECK( run.world.lights.empty() );		// gone after the fade
    }
    CHECK( most[ 1 ] == 1 && added[ 1 ] == 1 && added[ 0 ] == burst );
    if ( burst == 40 ) CHECK( most[ 0 ] == 7 );
    const float full = *std::max_element( mean[ 0 ].begin(), mean[ 0 ].end() );
    for ( size_t i = 0; i < mean[ 0 ].size(); ++i ) worst = Max( worst, std::fabs( mean[ 0 ][ i ] - mean[ 1 ][ i ] ) / full );
    if ( burst == 1 ) for ( size_t i = 0; i < mean[ 0 ].size(); ++i ) CHECK( mean[ 0 ][ i ] == mean[ 1 ][ i ] );
  }
  std::printf( "worst tic mean against the pile: %.1f%% of its brightness\n", worst * 100.0f );
  CHECK( worst < LIMIT );

  // Every flash draws a radius, and a wall near the end of the light's reach shows
  // it: a burst that kept its first one burned a quarter too bright or too dark.
  // At the very rim (220) one light has one edge where the pile had several.
  float centre = 0.0f;
  for ( float d : { 0.0f, 60.0f, 120.0f, 180.0f, 220.0f } ) {
    float pile = 0.0f; unsigned int seed = 1;
    { Run run( 0 ); draw = [&] { seed = 69069u * seed + 1u; return ( seed & 0x7fff ) / 32768.0f; };
      for ( int i = 0; i < 3010; ++i ) { run.Tic( true ); if ( i >= 10 ) for ( int o = 0; o < 16; ++o ) pile += Wall( run.Draw( o ), d ) / ( 3000 * 16 ); } }
    if ( d == 0.0f ) centre = pile;
    for ( float first : { 0.0f, 0.5f, 1.0f } ) { Run run( gun ); int drawn = 0;
      draw = [&] { return drawn++ == 0 ? first : 1.0f - first; };
      for ( int i = 0; i < 10; ++i ) run.Tic( true );
      const float held = Wall( run.Draw( 8 ), d );
      CHECK( std::fabs( held - pile ) < ( d < 200.0f ? 0.04f * pile : 0.01f * centre ) ); }
    draw = [] { return 0.5f; };
  }

  // 2. Burning with the muzzle still, the light does not change at all, however often it is drawn.
  { Run run( gun ); for ( int i = 0; i < 10; ++i ) { run.Tic( true ); run.Draw( 8 ); }
    const Lights first = run.Draw( 16 ); const int reshaped = run.world.reshaped;
    CHECK( std::fabs( Bright( first ) - 3.125f ) < 0.001f );
    for ( int i = 0; i < 20; ++i ) { run.Tic( true ); for ( int o : { 0, 5, 16 } ) { const Lights l = run.Draw( o );
      CHECK( l.size() == 1 && Bright( l ) == Bright( first ) && l[ 0 ].lightRadius == first[ 0 ].lightRadius ); } }
    CHECK( run.world.reshaped == reshaped );
    run.muzzle = idVec3( 40, 50, 60 ); run.Tic( true ); CHECK( run.Draw( 0 )[ 0 ].origin == run.muzzle );

    // 3. The same tic again, a tic predicted again, and a pause change nothing.
    const Lights before = run.Draw( 3 );
    const auto same = [&] { const Lights l = run.Draw( 3 ); CHECK( l.size() == 1 && Same( l[ 0 ], before[ 0 ] ) ); };
    for ( int i = 0; i < 30; ++i ) run.Raise();
    same();
    const int now = gameLocal.time; gameLocal.isNewFrame = false;
    for ( int back = 6; back >= 0; --back ) { gameLocal.time = now - back * 16; run.Raise(); }
    gameLocal.isNewFrame = true; CHECK( gameLocal.time == now ); same();
    for ( int i = 0; i < 100; ++i ) run.Draw( 0 );
    same(); run.Tic( true ); CHECK( run.Draw( 3 ).size() == 1 && Bright( run.Draw( 3 ) ) == Bright( before ) && run.world.added == 1 );
  }

  // A single shot raised twice on its tic is still that shot.
  { Lights shot[ 2 ]; for ( int twice = 0; twice < 2; ++twice ) { Run run( gun ); run.Tic( true ); if ( twice ) run.Raise(); shot[ twice ] = run.Draw( 7 ); }
    CHECK( shot[ 0 ].size() == 1 && shot[ 1 ].size() == 1 && Same( shot[ 0 ][ 0 ], shot[ 1 ][ 0 ] ) ); }

  // 4. A frame that runs several tics gives the light those tics give one by one.
  { float bright[ 2 ]; for ( int whole = 0; whole < 2; ++whole ) { Run run( gun );
      for ( int i = 0; i < 4; ++i ) { run.Tic( true ); if ( !whole ) run.Draw( 0 ); }
      const Lights l = run.Draw( 5 ); CHECK( l.size() == 1 ); bright[ whole ] = Bright( l ); }
    CHECK( bright[ 0 ] == bright[ 1 ] ); }

  // 5. Slow motion: one light, as bright as at full speed. The pile filled the pool.
  for ( int step : { 1, 4, 8 } ) { Run run( gun ); gameLocal.msec = step;
    for ( int i = 0; i < 400 / step; ++i ) { run.Tic( true ); CHECK( run.Draw( 0 ).size() == 1 ); }
    CHECK( std::fabs( Bright( run.Draw( 0 ) ) - 3.125f ) < 0.001f );
    gameLocal.msec = 16; run.Tic( true );		// back to full speed
    CHECK( run.Draw( 0 ).size() == 1 && std::fabs( Bright( run.Draw( 0 ) ) - 3.125f ) < 0.001f && run.world.added == 1 );
    gameLocal.msec = step; run.Tic( true ); CHECK( run.Draw( 0 ).size() == 1 && run.world.added == 1 ); }
  { Run run( 0 ); gameLocal.msec = 4; for ( int i = 0; i < 100; ++i ) run.Tic( true ); CHECK( run.Draw( 0 ).size() == MAX_CLASSIC_FLASHES ); }

  // 6. Any gap longer than a tic is a new flash. Weapons with one shot every two
  // tics or more look exactly as they did.
  for ( int gap = 2; gap <= 8; ++gap ) { std::vector<Lights> seen[ 2 ];
    for ( int id = 0; id < 2; ++id ) { Run run( id ? gun : 0 );
      for ( int i = 0; i < 40; ++i ) { run.Tic( i % gap == 0 ); for ( int o : { 0, 7, 15 } ) seen[ id ].push_back( run.Draw( o ) ); } }
    for ( size_t i = 0; i < seen[ 0 ].size(); ++i ) { CHECK( seen[ 0 ][ i ].size() == seen[ 1 ][ i ].size() );
      for ( size_t k = 0; k < seen[ 0 ][ i ].size(); ++k ) CHECK( Same( seen[ 0 ][ i ][ k ], seen[ 1 ][ i ][ k ] ) ); } }

  // 7. A snapshot that skips tics mid-burst: the old light fades under the new one,
  // so the brightness stays near the pile's, and one light is left soon after.
  for ( int skip = 2; skip <= 5; ++skip ) { Run run( gun ); for ( int i = 0; i < 20; ++i ) { run.Tic( true ); run.Draw( 0 ); }
    gameLocal.time += ( skip - 1 ) * 16; run.Tic( true );
    CHECK( run.Draw( 0 ).size() == 2 );
    for ( int i = 0; i < 7; ++i ) { CHECK( Bright( run.Draw( 8 ) ) < 3.7f ); run.Tic( true ); }
    CHECK( run.Draw( 0 ).size() == 1 && std::fabs( Bright( run.Draw( 0 ) ) - 3.125f ) < 0.1f ); }

  // 8. Another weapon object, of the same player after a quick change or of anyone
  // else, never takes over the light. Both can burn at once.
  { Run run( gun ); for ( int i = 0; i < 10; ++i ) { run.Tic( true ); run.Draw( 0 ); }
    const int other = G_NewClassicFlashSource(); CHECK( other != gun && other != 0 );
    run.source = other; run.Tic( true ); CHECK( run.Draw( 0 ).size() == 2 && run.world.added == 2 );
    for ( int i = 0; i < 8; ++i ) run.Tic( true );
    CHECK( run.Draw( 0 ).size() == 1 );
    for ( int i = 0; i < 20; ++i ) { run.Tic( true ); run.source = gun; run.Raise(); run.source = other; }
    CHECK( run.Draw( 0 ).size() == 2 && std::fabs( Bright( run.Draw( 0 ) ) - 6.25f ) < 0.001f ); }

  // 9. Shadows: the weapon's own light id, kept while held, gone while the
  // flashlight has the slot, and back after.
  { Run run( gun ); const auto is = [&]( bool casts ) { const Lights l = run.Draw( 0 );
      CHECK( l.size() == 1 && l[ 0 ].noShadows == !casts && l[ 0 ].lightId == ( casts ? 100 : 0 ) ); };
    run.Tic( true ); is( true ); run.Tic( true ); is( true );
    run.shadowId = 0; run.Tic( true ); is( false ); run.shadowId = 100; run.Tic( true ); is( true ); CHECK( run.world.added == 1 ); }

  // 10. A new map or a loaded save, back at an earlier time, and a rewound recording.
  { Run run( gun, 50000 ); for ( int i = 0; i < 10; ++i ) { run.Tic( true ); run.Draw( 0 ); }
    G_FreeClassicLights(); CHECK( run.world.lights.empty() ); CHECK( run.Draw( 0 ).empty() );
    gameLocal.time = 1000; CHECK( run.Draw( 0 ).empty() );
    run.Tic( true ); CHECK( std::fabs( Bright( run.Draw( 0 ) ) - 1.0f ) < 0.001f );	// starts over, as a first shot
    for ( int i = 0; i < 10; ++i ) run.Tic( true );
    run.Draw( 0 ); gameLocal.time -= 400;
    CHECK( run.Draw( 0 ).empty() ); run.Tic( true ); CHECK( run.Draw( 0 ).size() == 1 ); }

  // 11. The authored flash casts only while no classic flash of its own weapon does.
  { Run run( gun ); CHECK( !G_ClassicFlashCastsFor( gun ) && !G_ClassicFlashCastsFor( 0 ) );
    run.Tic( true ); const int shot = gameLocal.time; CHECK( G_ClassicFlashCastsFor( gun ) );
    CHECK( !G_ClassicFlashCastsFor( G_NewClassicFlashSource() ) );		// somebody else's gun
    gameLocal.isNewFrame = false; run.Raise(); CHECK( G_ClassicFlashCastsFor( gun ) );	// predicted again
    gameLocal.time = shot - 32; run.Raise(); CHECK( G_ClassicFlashCastsFor( gun ) );
    gameLocal.isNewFrame = true; gameLocal.time = shot + CLASSIC_MUZZLEFLASH_TIME - 1; CHECK( G_ClassicFlashCastsFor( gun ) );
    gameLocal.time = shot + CLASSIC_MUZZLEFLASH_TIME; CHECK( !G_ClassicFlashCastsFor( gun ) );	// burnt out, drawn or not
    for ( int i = 0; i < 20; ++i ) { run.Tic( true ); CHECK( G_ClassicFlashCastsFor( gun ) ); }
    run.shadowId = 0; run.Tic( true ); run.Draw( 0 ); CHECK( !G_ClassicFlashCastsFor( gun ) );	// flashlight on, or shadows off
    run.shadowId = 100; run.Tic( true ); CHECK( G_ClassicFlashCastsFor( gun ) );
    g_classicDynamicLights.on = false; run.Draw( 0 ); CHECK( !G_ClassicFlashCastsFor( gun ) );
    run.Tic( true ); CHECK( !G_ClassicFlashCastsFor( gun ) ); g_classicDynamicLights.on = true; }

  // 12. testClassicLight passes no weapon: each one is a flash of its own.
  { Run run( 0 ); run.Tic( true ); run.Raise(); run.Tic( true ); CHECK( run.Draw( 0 ).size() == 3 ); }
  std::puts( "classic flash hold: one light a burst, as bright as the pile" );
}
'''


def read(path: str) -> str:
    return (ROOT / path).read_text(encoding="latin1").replace("\r\n", "\n")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def pool_source() -> str:
    source = read(CLASSIC)
    start = source.index("const int\tMAX_CLASSIC_FLASHES")
    state = source[start:source.index("/*\n", source.index("static idRandom", start))]
    return state + "\n".join(function_body(source, signature) for signature in (
        "static bool G_ClassicFlashAllowed(",
        "static void G_ReleaseClassicFlashSuppress(",
        "static classicFlash_t *G_AllocClassicFlash(",
        "int G_NewClassicFlashSource(",
        "bool G_ClassicFlashCastsFor(",
        "static bool G_HoldClassicFlash(",
        "static void G_ClassicHeldFlash(",
        "static classicFlash_t *G_FindClassicExplosionFlash(",
        "static void G_SuppressClassicFlashEnclosers(",
        "static void G_RaiseClassicFlash(",
        "void G_ClassicMuzzleFlash(",
        "void G_UpdateClassicLights(",
        "void G_FreeClassicLights(",
    ))


def check_wiring() -> None:
    weapon = read("src/game/Weapon.cpp")
    require("classicFlashSource = G_NewClassicFlashSource();" in function_body(weapon, "rvWeapon::rvWeapon ("),
            "a weapon object has no flash id of its own")
    require(weapon.count("classicFlashSource") == 3, "the flash id must be set once, passed twice and never saved")
    flash = function_body(weapon, "void rvWeapon::MuzzleFlash (")
    call = re.search(r"G_ClassicMuzzleFlash\( spawnArgs, classicOrigin,\s*classicShadows \? \( WPLIGHT_MUZZLEFLASH \+ 1 \) \* 100 "
                     r"\+ owner->entityNumber : 0, classicShadows,\s*classicFlashSource \);", flash)
    require(call is not None, "the weapon no longer hands over its shadow id and its flash id")
    casts = "light.noShadows = !MuzzleFlashCastsShadows() || G_ClassicFlashCastsFor( classicFlashSource );"
    require(call.end() < flash.find(casts) < flash.find("lightWorld.noShadows = light.noShadows;"),
            "the authored flash must leave its shadows to the classic flash raised just before it")

    # A weapon change frees the object and makes a new one, so the id changes with it.
    change = function_body(read("src/game/Player.cpp"), "void idPlayer::SetWeapon(")
    require(0 <= change.find("delete weapon;") < change.find("typeInfo->CreateInstance()"), "idPlayer::SetWeapon reuses the weapon object")

    # A loaded save and a new map both go through MapClear, which empties the pool.
    game = read("src/game/Game_local.cpp")
    require("G_FreeClassicLights();" in function_body(game, "void idGameLocal::MapClear("), "MapClear leaves flashes alive")
    require("MapClear( true );" in function_body(game, "void idGameLocal::MapShutdown("), "MapShutdown no longer clears the map")
    require("MapShutdown();" in function_body(game, "bool idGameLocal::InitFromSaveGame("), "loading a save no longer shuts the map down")

    # Game time only: no wall clock decides whether or how long a flash is held.
    source = read(CLASSIC)
    for signature in ("static bool G_HoldClassicFlash(", "static void G_ClassicHeldFlash(", "void G_UpdateClassicLights("):
        require(re.search(r"realClientTime|Milliseconds|GetUserCmdHz|GetMHz", function_body(source, signature)) is None,
                f"{signature} depends on real time or a tic rate")


def main() -> None:
    check_wiring()
    compiler = next((shutil.which(name) for name in ("clang++", "g++", "c++") if shutil.which(name)), None)
    require(compiler is not None, "a C++ compiler is required")
    temporary = ROOT / ".tmp"
    temporary.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=temporary, prefix="flash-hold-") as directory:
        source, executable = Path(directory) / "flash.cpp", Path(directory) / "flash.exe"
        source.write_text(DOUBLES + pool_source() + MAIN.replace("LIMIT", "0.05f"), encoding="utf-8")
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-const-variable",
                        str(source), "-o", str(executable)], check=True, timeout=60)
        subprocess.run([str(executable)], check=True, timeout=30)
    print("classic_flash_hold_contract: ok")


if __name__ == "__main__":
    main()

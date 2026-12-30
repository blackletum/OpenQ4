#!/usr/bin/env python3
"""g_protectCompanions keeps friendly characters and their vehicles alive (#270).

``god`` covers the player and the vehicle the player is in. This is the switch
for everyone else on that side. The test compiles the production decision
(idGameLocal::IsProtectedCompanion) against small doubles and checks that:

* it covers friendly characters, a vehicle a friendly character drives and the
  marines' tram, and nobody else: no enemy, no player, no vehicle that only the
  player drives, no parked vehicle;
* it does nothing in multiplayer or while the cvar is off, its default;
* a mission can still kill the companion it means to: "noGod" damage goes
  through, and so does any hit on a victim a script left with 1 to 10 health;
* every way such an entity loses health asks it, and nothing about it is saved.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
from pathlib import Path

from filesystem_case_segments import function_body

ROOT = Path(__file__).resolve().parents[2]

DOUBLES = r'''
#include <cstdio>
#include <cstdlib>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while(0)
struct Cvar { bool on=false; bool GetBool() const { return on; } } g_protectCompanions;
struct idDict { bool noGod=false; bool GetBool(const char *) const { return noGod; } };
// one bit a class, base classes included
enum { ENTITY=1, ACTOR=2, PLAYER=4, AI=8, VEHICLE=16, TRAM=32, MARINE_TRAM=64 };
struct idEntity { int type=ENTITY, health=100; bool IsType(int t) const { return (type & t)!=0; } };
struct idActor : idEntity { int team=0; idActor() { type|=ACTOR; } };
struct idPlayer : idActor { idPlayer() { type|=PLAYER; } static int GetClassType() { return PLAYER; } };
struct idAI : idActor { explicit idAI(int side) { type|=AI; team=side; } static int GetClassType() { return AI; } };
struct rvVehiclePosition { idActor *driver=nullptr; idActor *GetDriver() const { return driver; } };
struct rvVehicle : idActor { std::vector<rvVehiclePosition> seats;
  explicit rvVehicle(std::vector<idActor*> drivers) { type|=VEHICLE; for(idActor *d:drivers) seats.push_back({d}); }
  int GetNumPositions() const { return int(seats.size()); }
  rvVehiclePosition *GetPosition(int i) { return &seats[i]; }
  static int GetClassType() { return VEHICLE; } };
struct rvTramCar_Marine : idEntity { rvTramCar_Marine() { type|=TRAM|MARINE_TRAM; } static int GetClassType() { return MARINE_TRAM; } };
struct idGameLocal { bool isMultiplayer=false; idPlayer *player=nullptr;
  idPlayer *GetLocalPlayer() const { return player; }
  bool IsProtectedCompanion( idEntity *ent, const idDict *damageDef ) const; };
'''

MAIN = r'''
int main() {
  idPlayer player; idGameLocal game; game.player=&player;
  idAI marine(0), strogg(1);
  idActor friendlyDriver, enemyDriver; enemyDriver.team=1;	// func_vehicle_driver: an idActor, not an idAI
  rvVehicle driven({&friendlyDriver}), shared({&player,&marine}), mine({&player,nullptr}), parked({nullptr}), hostile({&enemyDriver});
  rvTramCar_Marine tram;
  idEntity crate; idActor bystander;
  const idDict bullet; idDict gib; gib.noGod=true;
  std::vector<idEntity*> covered{&marine,&driven,&shared,&tram};
  std::vector<idEntity*> others{&player,&strogg,&mine,&parked,&hostile,&crate,&bystander};
  const auto all=[&](bool companions, const idDict *damage) {
    for(idEntity *e:covered) CHECK(game.IsProtectedCompanion(e,damage)==companions);
    for(idEntity *e:others) CHECK(!game.IsProtectedCompanion(e,damage));
  };
  CHECK(!g_protectCompanions.on); all(false,&bullet); all(false,nullptr);
  g_protectCompanions.on=true; all(true,&bullet); all(true,nullptr);
  // a script's deadly damage types get through, as they do under god
  all(false,&gib);
  // building_b, convoy1 and mcc_landing leave a victim 1 to 10 health and let the next hit kill
  for(idEntity *e:covered) {
    for(int health:{-5,0,1,10}) { e->health=health; CHECK(!game.IsProtectedCompanion(e,&bullet)); }
    e->health=11; CHECK(game.IsProtectedCompanion(e,&bullet)); e->health=100;
  }
  game.isMultiplayer=true; all(false,&bullet); game.isMultiplayer=false;
  // no player yet: only the marines' tram is known to be friendly
  game.player=nullptr;
  for(idEntity *e:covered) CHECK(game.IsProtectedCompanion(e,&bullet)==(e==&tram));
  std::puts("companion protection: friendly characters, their vehicles and the tram only; scripted deaths, multiplayer and off pass through");
}
'''


def read(path: str) -> str:
    return (ROOT / path).read_text(encoding="latin1")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def check_wiring() -> None:
    declaration = re.search(r'idCVar g_protectCompanions\(\s*"g_protectCompanions",\s*"([^"]*)",\s*([^,]*),',
                            read("src/game/gamesys/SysCvar.cpp"))
    require(declaration is not None, "g_protectCompanions is not declared")
    require(declaration.group(1) == "0", "g_protectCompanions must be off by default")
    # neither archived nor marked "no cheat", so a server's cheat protection holds it too
    require([flag.strip() for flag in declaration.group(2).split("|")] == ["CVAR_GAME", "CVAR_BOOL"],
            "g_protectCompanions must stay an unarchived cheat")

    # Each place a companion loses health asks first, and the hit still registers.
    actor = read("src/game/Actor.cpp")
    guard = re.compile(r"if \( !gameLocal\.IsProtectedCompanion\( this, (\w+) \) \) \{\s*AdjustHealthByDamage ?\( damage \);\s*\}")
    for signature, definition in (("void idActor::Damage(", "damageDef"), ("void idActor::ApplyDamage(", "NULL")):
        body = function_body(actor, signature)
        require([m.group(1) for m in guard.finditer(body)] == [definition], f"{signature} does not guard the health loss")
        require(body.count("AdjustHealthByDamage") == 1, f"{signature} has an unguarded health loss")
        require(body.index("IsProtectedCompanion") < body.index("Pain( inflictor, attacker, damage, dir, location );", body.index("IsProtectedCompanion")),
                f"{signature} no longer reports the pain")
    vehicle = function_body(read("src/game/vehicle/Vehicle.cpp"), "void rvVehicle::Damage (")
    protected = re.search(r"if \( gameLocal\.IsProtectedCompanion\( this, damageDef \) \) \{\s*damage = 0;\s*\}", vehicle)
    require(protected is not None and protected.start() < vehicle.index("health -= damage;"), "rvVehicle::Damage does not spare a companion's vehicle")
    tram = function_body(read("src/game/SplineMover.cpp"), "void rvTramCar_Marine::Damage(")
    require(re.search(r"if\( !gameLocal\.IsProtectedCompanion\( this, gameLocal\.FindEntityDefDict\( damageDefName, false \) \) \) \{\s*rvTramCar::Damage\(", tram)
            is not None, "rvTramCar_Marine::Damage does not spare the tram")

    # Scripted kills never ask: they call Killed directly.
    kill = function_body(read("src/game/ai/AI_events.cpp"), "void idAI::Event_RealKill(")
    require("Killed( this, this, 0, vec3_zero, INVALID_JOINT );" in kill and "Damage" not in kill,
            "a script's kill() now goes through damage, which the cheat would stop")
    require("g_protectCompanions" not in read("src/game/gamesys/SaveGame.cpp"), "the cheat must stay out of the save")


def main() -> None:
    check_wiring()
    compiler = next((shutil.which(name) for name in ("clang++", "g++", "c++") if shutil.which(name)), None)
    require(compiler is not None, "a C++ compiler is required")
    body = function_body(read("src/game/Game_local.cpp"), "bool idGameLocal::IsProtectedCompanion(")
    temporary = ROOT / ".tmp"
    temporary.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=temporary, prefix="companion-") as directory:
        source, executable = Path(directory) / "companion.cpp", Path(directory) / "companion.exe"
        source.write_text(DOUBLES + body + MAIN, encoding="utf-8")
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(executable)], check=True, timeout=60)
        subprocess.run([str(executable)], check=True, timeout=30)
    print("companion_protection_contract: ok")


if __name__ == "__main__":
    main()

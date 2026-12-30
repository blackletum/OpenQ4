// Runs the production idAI::Event_SetOrigin and Event_SetWorldOrigin (#325).
// dead_ragdoll_placement.py fills in both bodies.
#include <cstdio>

static int checks = 0, failures = 0;
#define CHECK( condition, ... ) do { checks++; if ( !( condition ) ) { failures++; printf( "FAIL %d: ", __LINE__ ); printf( __VA_ARGS__ ); printf( "\n" ); } } while ( 0 )

struct idVec3 { float x, y, z; };
struct idEntity {
	int placed = 0, placedInWorld = 0;
	void Event_SetOrigin( const idVec3 & ) { placed++; }
	void Event_SetWorldOrigin( const idVec3 & ) { placedInWorld++; }
};
struct idAI : idEntity {
	struct { bool dead; } aifl = { false };
	struct { bool active; bool IsActive( void ) const { return active; } } af = { false };
	void Event_SetOrigin( const idVec3 &org );
	void Event_SetWorldOrigin( const idVec3 &org );
};

void idAI::Event_SetOrigin( const idVec3 &org ) {
// @LOCAL@
}

void idAI::Event_SetWorldOrigin( const idVec3 &org ) {
// @WORLD@
}

int main( void ) {
	const idVec3 org = { 1, 2, 3 };
	for ( int state = 0; state < 4; state++ ) {
		idAI ai;
		ai.aifl.dead = ( state & 1 ) != 0;
		ai.af.active = ( state & 2 ) != 0;
		const int expected = state == 3 ? 0 : 1;
		ai.Event_SetOrigin( org );
		CHECK( ai.placed == expected && ai.placedInWorld == 0, "setOrigin: dead %d, ragdoll %d, moved %d times", ai.aifl.dead, ai.af.active, ai.placed );
		ai.Event_SetWorldOrigin( org );
		CHECK( ai.placed == expected && ai.placedInWorld == expected, "setWorldOrigin: dead %d, ragdoll %d, moved %d times", ai.aifl.dead, ai.af.active, ai.placedInWorld );
	}

	// the script's loop: it places the monster on every frame, and goes on after its death
	idAI boss;
	for ( int frame = 0; frame < 100; frame++ ) {
		boss.aifl.dead = frame >= 50;
		boss.af.active = frame >= 52;	// a script may still place a corpse before its ragdoll starts
		boss.Event_SetWorldOrigin( org );
	}
	CHECK( boss.placedInWorld == 52, "the loop moved the monster %d times instead of 52", boss.placedInWorld );
	printf( "dead_ragdoll_placement: %d checks, %d failures\n", checks, failures );
	return failures ? 1 : 0;
}

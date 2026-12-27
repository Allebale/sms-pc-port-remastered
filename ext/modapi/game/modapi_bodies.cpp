// The mod API's bodies (api->bodies): solid shapes of a mod's own, made of triangles and moved by
// the mod (a floating raft, a lift), put into the stage's moving collision each frame as the game's
// own moving platforms are (TMapCollisionMove: their triangles in the grid's move lists, which
// TMap::perform empties every frame). A general tool for any mod.
//
// TMap::perform calls port_mod_bodies_frame right after emptying the move lists (patch
// zzzzzzzzzzzz-ext-29-mod-bodies), before Mario and the rest look at the ground.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <new>
#include "../modapi_bridge.h"

#include <Map/Map.hpp>
#include <Map/MapData.hpp>
#include <Map/MapCollisionData.hpp>
#include <Map/MapCollisionEntry.hpp>
#include <Player/Mario.hpp>

TMario* PortPlayerMario(int i); // modapi_game.cpp: each player's Mario (0, co-op's 1)

namespace {

const int kBodies    = 256;
const int kTriangles = 1024;   // a body's most
const u32 kReserve   = 512;    // move list entries left for the game's own moving things

struct Body {
	SmsMod* mod;
	float* corners;            // its own, 9 floats a triangle
	TBGCheckData* data;        // its triangles in the world (malloc'd: not the stage's heap)
	int triangles;
	u16 ground;
	bool placed;
	float place[3][4];
	const TMapCollisionData* stage; // the stage's collision it was made in
};
Body s_bodies[kBodies];

Body* bodyOf(SmsBody body)
{
	if (body < 1 || body > (SmsBody)kBodies || !s_bodies[body - 1].corners)
		return NULL;
	return &s_bodies[body - 1];
}

void freeBody(Body& b)
{
	if (b.data) {
		for (int i = 0; i < b.triangles; i++)
			b.data[i].~TBGCheckData();
		free(b.data);
	}
	free(b.corners);
	memset(&b, 0, sizeof b);
}

// the grid cells a triangle's box covers (as getGridArea counts them for moving ground), to know the
// list entries it takes
u32 cellsOf(const TMapCollisionData* c, const JGeometry::TVec3<f32>* p)
{
	f32 x0 = p[0].x, x1 = p[0].x, z0 = p[0].z, z1 = p[0].z;
	for (int k = 1; k < 3; k++) {
		if (p[k].x < x0) x0 = p[k].x;
		if (p[k].x > x1) x1 = p[k].x;
		if (p[k].z < z0) z0 = p[k].z;
		if (p[k].z > z1) z1 = p[k].z;
	}
	const int cx = (int)((x1 - x0) / 1024.0f) + 2, cz = (int)((z1 - z0) / 1024.0f) + 2;
	(void)c;
	return (u32)(cx * cz);
}

} // namespace

extern "C" SmsBody modg_bodies_create(SmsMod* mod, const SmsVec3* corners, int triangles, uint32_t ground)
{
	if (!mod || !corners || triangles < 1 || triangles > kTriangles || !gpMapCollisionData)
		return 0;
	for (int i = 0; i < kBodies; i++) {
		Body& b = s_bodies[i];
		if (b.corners && b.stage != gpMapCollisionData)
			freeBody(b); // a stage before this one's
		if (b.corners)
			continue;
		b.corners = (float*)malloc(sizeof(float) * 9 * triangles);
		b.data    = (TBGCheckData*)malloc(sizeof(TBGCheckData) * triangles);
		if (!b.corners || !b.data) {
			freeBody(b);
			return 0;
		}
		for (int t = 0; t < triangles * 3; t++) {
			b.corners[t * 3]     = corners[t].x;
			b.corners[t * 3 + 1] = corners[t].y;
			b.corners[t * 3 + 2] = corners[t].z;
		}
		for (int t = 0; t < triangles; t++) {
			new (&b.data[t]) TBGCheckData();
			b.data[t].mBGType = (u16)ground;
			b.data[t].mData   = 0;
			b.data[t].mActor  = NULL;
		}
		b.mod       = mod;
		b.triangles = triangles;
		b.ground    = (u16)ground;
		b.placed    = false;
		b.stage     = gpMapCollisionData;
		return (SmsBody)(i + 1);
	}
	return 0;
}

extern "C" int modg_bodies_place(SmsBody body, const float place[3][4])
{
	Body* b = bodyOf(body);
	if (!b || !place)
		return 0;
	memcpy(b->place, place, sizeof b->place);
	b->placed = true;
	// its triangles where they are now (checkGround reads them through the lists each frame)
	for (int t = 0; t < b->triangles; t++) {
		JGeometry::TVec3<f32> p[3];
		for (int k = 0; k < 3; k++) {
			const float* c = &b->corners[(t * 3 + k) * 3];
			p[k].x = place[0][0] * c[0] + place[0][1] * c[1] + place[0][2] * c[2] + place[0][3];
			p[k].y = place[1][0] * c[0] + place[1][1] * c[1] + place[1][2] * c[2] + place[1][3];
			p[k].z = place[2][0] * c[0] + place[2][1] * c[1] + place[2][2] * c[2] + place[2][3];
		}
		b->data[t].setVertex(p[0], p[1], p[2]);
	}
	return 1;
}

extern "C" int modg_bodies_hide(SmsBody body)
{
	Body* b = bodyOf(body);
	if (!b)
		return 0;
	b->placed = false;
	return 1;
}

extern "C" int modg_bodies_destroy(SmsMod* mod, SmsBody body)
{
	Body* b = bodyOf(body);
	if (!b || b->mod != mod)
		return 0;
	freeBody(*b);
	return 1;
}

extern "C" int modg_bodies_standing(SmsBody body, int player)
{
	Body* b = bodyOf(body);
	TMario* mario = PortPlayerMario(player);
	if (!b || !b->placed || !mario)
		return 0;
	const TBGCheckData* ground = mario->mGroundPlane;
	return ground >= b->data && ground < b->data + b->triangles ? 1 : 0;
}

extern "C" void modg_bodies_unload(SmsMod* mod)
{
	for (int i = 0; i < kBodies; i++)
		if (s_bodies[i].corners && s_bodies[i].mod == mod)
			freeBody(s_bodies[i]);
}

// Each frame, just after TMap::perform empties the move lists: every placed body of this stage into
// them, while they leave room for the game's own moving things
extern "C" void port_mod_bodies_frame(void)
{
	TMapCollisionData* c = gpMapCollisionData;
	if (!c)
		return;
	for (int i = 0; i < kBodies; i++) {
		Body& b = s_bodies[i];
		if (!b.corners || !b.placed || b.stage != c)
			continue;
		for (int t = 0; t < b.triangles; t++) {
			const u32 room = c->unk3C > c->unk38 ? c->unk3C - c->unk38 : 0;
			JGeometry::TVec3<f32> p[3];
			p[0] = b.data[t].mPoint1;
			p[1] = b.data[t].mPoint2;
			p[2] = b.data[t].mPoint3;
			if (room < cellsOf(c, p) + kReserve)
				return; // the lists are full enough: the rest of the bodies not solid this frame
			c->addCheckDataToGrid(&b.data[t], TMapCollisionBase::KIND_MOVE);
		}
	}
}

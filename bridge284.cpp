// GPU fluid bridge, PhysX 2.8.4 side. A second PhysX SDK (NVIDIA's 2.8.4 runtime,
// which runs fluids on the GPU through CUDA) lives next to the game's 2.6.4 SDK.
// For every game scene that owns a fluid there is a "twin" 2.8.4 scene holding a
// copy of the scene's collision (static shapes, and moving objects as kinematic
// actors) and a hardware twin of each fluid, which writes its particles straight
// into the game's own particle buffers. Compiled against the PhysX 2.8.4 headers;
// see bridge284.h for the interface.
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <map>
#include "NxPhysics.h"
#include "NxCooking.h"
#include "NxStream.h"
#include "bridge284.h"

typedef NxPhysicsSDK* (__cdecl *PFN_Create)(NxU32, NxUserAllocator*, NxUserOutputStream*, const NxPhysicsSDKDesc&, NxSDKCreateError*, const char*);
typedef bool (__cdecl *PFN_CookInit)(NxUserAllocator*, NxUserOutputStream*);
typedef bool (__cdecl *PFN_CookTri)(const NxTriangleMeshDesc&, NxStream&);
typedef bool (__cdecl *PFN_CookCvx)(const NxConvexMeshDesc&, NxStream&);

static BridgeLogFn   g_log;
static NxPhysicsSDK* g_sdk;
static PFN_CookTri   g_cookTri;
static PFN_CookCvx   g_cookCvx;
static double        g_qpcMs;

class Out : public NxUserOutputStream {
public:
    LONG n;
    Out() : n(0) {}
    void reportError(NxErrorCode c, const char* m, const char*, int) { if (g_log && InterlockedIncrement(&n) <= 200) g_log("  [2.8.4 error %d] %s", c, m); }
    NxAssertResponse reportAssertViolation(const char* m, const char*, int) { if (g_log) g_log("  [2.8.4 assert] %s", m); return NX_AR_CONTINUE; }
    void print(const char* m) { if (g_log) g_log("  [2.8.4] %s", m); }
};
static Out g_out;

class MemStream : public NxStream {
public:
    std::vector<NxU8> d; mutable size_t rp;
    MemStream() : rp(0) {}
    NxU8 readByte() const { NxU8 v; readBuffer(&v, 1); return v; }
    NxU16 readWord() const { NxU16 v; readBuffer(&v, 2); return v; }
    NxU32 readDword() const { NxU32 v; readBuffer(&v, 4); return v; }
    float readFloat() const { float v; readBuffer(&v, 4); return v; }
    double readDouble() const { double v; readBuffer(&v, 8); return v; }
    void readBuffer(void* b, NxU32 n) const { if (rp + n <= d.size()) memcpy(b, &d[rp], n); else memset(b, 0, n); rp += n; }
    NxStream& storeByte(NxU8 v) { return storeBuffer(&v, 1); }
    NxStream& storeWord(NxU16 v) { return storeBuffer(&v, 2); }
    NxStream& storeDword(NxU32 v) { return storeBuffer(&v, 4); }
    NxStream& storeFloat(NxReal v) { return storeBuffer(&v, 4); }
    NxStream& storeDouble(NxF64 v) { return storeBuffer(&v, 8); }
    NxStream& storeBuffer(const void* b, NxU32 n) { const NxU8* p = (const NxU8*)b; d.insert(d.end(), p, p + n); return *this; }
};

static LONGLONG Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

static NxMat34 Pose(const float* p)
{
    NxMat34 m; m.id();
    if (p) { m.M.setRowMajor(p); m.t = NxVec3(p[9], p[10], p[11]); }
    return m;
}

// ---------------------------------------------------------------- SDK
extern "C" int Bridge_Init(BridgeLogFn log)
{
    g_log = log;
    if (g_sdk) return 1;
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpcMs = 1000.0 / (double)f.QuadPart; }
    const char* ldPath = "C:\\Program Files (x86)\\NVIDIA Corporation\\PhysX\\Common\\PhysXLoader.dll";
    char pf[MAX_PATH], buf[MAX_PATH];
    if (GetEnvironmentVariableA("ProgramFiles(x86)", pf, MAX_PATH)) {   // honour a non-default Program Files
        _snprintf(buf, MAX_PATH, "%s\\NVIDIA Corporation\\PhysX\\Common\\PhysXLoader.dll", pf); ldPath = buf;
    }
    HMODULE ld = LoadLibraryExA(ldPath, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    log("gpu: PhysX 2.8.4 loader %s -> %p (err %lu)", ldPath, ld, ld ? 0 : GetLastError());
    if (!ld) return 0;
    PFN_Create create = (PFN_Create)GetProcAddress(ld, "NxCreatePhysicsSDK");
    if (!create) { log("gpu: loader has no NxCreatePhysicsSDK"); return 0; }
    NxPhysicsSDKDesc sd;
    sd.flags &= ~NX_SDKF_NO_HARDWARE;   // the default is "no hardware"
    sd.gpuHeapSize = 64;                // MB (power of two). The game is 32-bit and short of address space
    sd.meshCacheSize = 16;              // MB of it for cooked fluid collision meshes
    NxSDKCreateError err = NXCE_NO_ERROR;
    // A GUID registered by the NVIDIA PhysX system software (DllTable) so the
    // update loader picks its installed 2.8.4.12 GPU core.
    g_sdk = create(NX_PHYSICS_SDK_VERSION, NULL, &g_out, sd, &err, "B1BD90FB-BC49-428a-8FF1-549B931E903E");
    if (!g_sdk) { log("gpu: 2.8.4 SDK creation failed (error %d)", (int)err); return 0; }
    int hw = (int)g_sdk->getHWVersion();
    log("gpu: 2.8.4 SDK %p getHWVersion=%d", g_sdk, hw);
    if (hw == NX_HW_VERSION_NONE) { log("gpu: no GPU PhysX (check the NVIDIA control panel PhysX processor setting)"); return 0; }

    sprintf(buf, "%.*s\\Engine\\v2.8.3\\PhysXCooking.dll", (int)(strstr(ldPath, "\\Common\\") - ldPath), ldPath);
    HMODULE ck = LoadLibraryExA(buf, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    PFN_CookInit ci = ck ? (PFN_CookInit)GetProcAddress(ck, "NxInitCooking") : NULL;
    g_cookTri = ck ? (PFN_CookTri)GetProcAddress(ck, "NxCookTriangleMesh") : NULL;
    g_cookCvx = ck ? (PFN_CookCvx)GetProcAddress(ck, "NxCookConvexMesh") : NULL;
    bool cookOk = ci && g_cookTri && g_cookCvx && ci(NULL, &g_out);
    log("gpu: cooking %s -> %p init=%d", buf, ck, (int)cookOk);
    if (!cookOk) return 0;
    return 1;
}

// ---------------------------------------------------------------- scenes
struct MeshKey { const void* key; unsigned nv, nt; bool operator<(const MeshKey& o) const {
    return key != o.key ? key < o.key : nv != o.nv ? nv < o.nv : nt < o.nt; } };
struct BScene {
    NxScene* s;
    std::map<MeshKey, NxConvexMesh*> convex;
    std::map<MeshKey, NxTriangleMesh*> tri;
    bool simulating;
    unsigned nActors, nFluids, nCookFail;
};

extern "C" void* Bridge_CreateScene(const float* g, float maxTimestep, unsigned maxIter, unsigned method, const unsigned* groups,
                                    const float* mb, int boundsPlanes)
{
    if (!g_sdk) return NULL;
    NxSceneDesc sd; sd.gravity = NxVec3(g[0], g[1], g[2]); sd.simType = NX_SIMULATION_SW;
    NxBounds3 bounds;
    if (mb) {   // the game scene's bounds: particles leaving them are removed (or stopped by the bounds planes)
        bounds.min = NxVec3(mb[0], mb[1], mb[2]); bounds.max = NxVec3(mb[3], mb[4], mb[5]);
        sd.maxBounds = &bounds; sd.boundsPlanes = boundsPlanes != 0;
        g_log("gpu: twin scene bounds %.1f %.1f %.1f .. %.1f %.1f %.1f, bounds planes %d", mb[0], mb[1], mb[2], mb[3], mb[4], mb[5], boundsPlanes);
    }
    sd.flags |= NX_SF_SIMULATE_SEPARATE_THREAD;     // overlap with the game's own CPU physics step
    NxScene* s = g_sdk->createScene(sd);
    g_log("gpu: twin scene %p (gravity %.2f %.2f %.2f, timestep %.4f x%u method %u)", s, g[0], g[1], g[2], maxTimestep, maxIter, method);
    if (!s) return NULL;
    if (maxTimestep > 0) s->setTiming(maxTimestep, maxIter ? maxIter : 1, (NxTimeStepMethod)method);
    if (groups) for (int i = 0; i < 32; i++) for (int j = 0; j < 32; j++)
        s->setGroupCollisionFlag((NxCollisionGroup)i, (NxCollisionGroup)j, (groups[i] >> j) & 1);
    BScene* b = new BScene(); b->s = s; b->simulating = false; b->nActors = b->nFluids = b->nCookFail = 0;
    return b;
}

static void Wait(BScene* b) { if (b->simulating) { b->s->fetchResults(NX_RIGID_BODY_FINISHED, true); b->simulating = false; } }

extern "C" void Bridge_ReleaseScene(void* bs)
{
    BScene* b = (BScene*)bs; if (!b) return;
    Wait(b);
    g_sdk->releaseScene(*b->s);
    for (std::map<MeshKey, NxConvexMesh*>::iterator i = b->convex.begin(); i != b->convex.end(); ++i)
        if (i->second && i->second->getReferenceCount() == 0) g_sdk->releaseConvexMesh(*i->second);
    for (std::map<MeshKey, NxTriangleMesh*>::iterator i = b->tri.begin(); i != b->tri.end(); ++i)
        if (i->second && i->second->getReferenceCount() == 0) g_sdk->releaseTriangleMesh(*i->second);
    g_log("gpu: twin scene released");
    delete b;
}

static NxConvexMesh* Convex(BScene* b, const BrShape& s)
{
    MeshKey k = { s.meshKey, s.nv, 0 };
    std::map<MeshKey, NxConvexMesh*>::iterator it = b->convex.find(k);
    if (it != b->convex.end()) return it->second;
    NxConvexMeshDesc d; d.numVertices = s.nv; d.points = s.verts; d.pointStrideBytes = 12; d.flags = NX_CF_COMPUTE_CONVEX;
    MemStream st; NxConvexMesh* m = g_cookCvx(d, st) ? g_sdk->createConvexMesh(st) : NULL;
    if (!m) b->nCookFail++;
    b->convex[k] = m;
    return m;
}

static NxTriangleMesh* Tri(BScene* b, const BrShape& s)
{
    MeshKey k = { s.meshKey, s.nv, s.nt };
    std::map<MeshKey, NxTriangleMesh*>::iterator it = b->tri.find(k);
    if (it != b->tri.end()) return it->second;
    NxTriangleMeshDesc d; d.numVertices = s.nv; d.points = s.verts; d.pointStrideBytes = 12;
    d.numTriangles = s.nt; d.triangles = s.tris; d.triangleStrideBytes = 12;
    MemStream st; NxTriangleMesh* m = g_cookTri(d, st) ? g_sdk->createTriangleMesh(st) : NULL;
    if (!m) b->nCookFail++;
    b->tri[k] = m;
    return m;
}

// ---------------------------------------------------------------- actors
extern "C" void* Bridge_CreateActor(void* bs, int kinematic, const float* pose, const BrShape* sh, unsigned n)
{
    BScene* b = (BScene*)bs; if (!b || !n) return NULL;
    Wait(b);
    std::vector<NxBoxShapeDesc> box; std::vector<NxSphereShapeDesc> sph; std::vector<NxCapsuleShapeDesc> cap;
    std::vector<NxConvexShapeDesc> cvx; std::vector<NxTriangleMeshShapeDesc> tri; std::vector<NxPlaneShapeDesc> pln;
    box.reserve(n); sph.reserve(n); cap.reserve(n); cvx.reserve(n); tri.reserve(n); pln.reserve(n);
    NxActorDesc a;
    for (unsigned i = 0; i < n; i++) {
        const BrShape& s = sh[i]; NxShapeDesc* d = NULL;
        switch (s.type) {
        case BR_BOX:     box.push_back(NxBoxShapeDesc()); box.back().dimensions = NxVec3(s.dims[0], s.dims[1], s.dims[2]); d = &box.back(); break;
        case BR_SPHERE:  sph.push_back(NxSphereShapeDesc()); sph.back().radius = s.dims[0]; d = &sph.back(); break;
        case BR_CAPSULE: cap.push_back(NxCapsuleShapeDesc()); cap.back().radius = s.dims[0]; cap.back().height = s.dims[1]; d = &cap.back(); break;
        case BR_CONVEX: { NxConvexMesh* m = Convex(b, s); if (!m) break; cvx.push_back(NxConvexShapeDesc()); cvx.back().meshData = m; d = &cvx.back(); break; }
        case BR_TRIMESH: { if (kinematic) break; NxTriangleMesh* m = Tri(b, s); if (!m) break; tri.push_back(NxTriangleMeshShapeDesc()); tri.back().meshData = m; d = &tri.back(); break; }
        case BR_PLANE:   if (kinematic) break; pln.push_back(NxPlaneShapeDesc()); pln.back().normal = NxVec3(s.dims[0], s.dims[1], s.dims[2]); pln.back().d = s.dims[3]; d = &pln.back(); break;
        }
        if (!d) continue;
        if (s.type != BR_PLANE) d->localPose = Pose(s.pose);
        d->group = (NxCollisionGroup)s.group;
        if (s.flags & BR_SF_DRAIN) d->shapeFlags |= NX_SF_FLUID_DRAIN;
        if (s.flags & BR_SF_TWOWAY) d->shapeFlags |= NX_SF_FLUID_TWOWAY;
        a.shapes.pushBack(d);
    }
    if (a.shapes.size() == 0) return NULL;
    NxBodyDesc body;
    if (kinematic) {
        body.flags |= NX_BF_KINEMATIC; body.mass = 1; body.massSpaceInertia = NxVec3(1, 1, 1);
        a.body = &body; a.density = 0;
    }
    a.globalPose = Pose(pose);
    NxActor* act = b->s->createActor(a);
    if (act) b->nActors++;
    return act;
}

extern "C" void Bridge_MoveActor(void* ba, const float* pose)
{
    if (ba) ((NxActor*)ba)->moveGlobalPose(Pose(pose));
}

extern "C" void Bridge_ReleaseActor(void* bs, void* ba)
{
    BScene* b = (BScene*)bs; if (!b || !ba) return;
    Wait(b);
    b->s->releaseActor(*(NxActor*)ba); b->nActors--;
}

// ---------------------------------------------------------------- fluids
struct BFluid { NxFluid* f; BScene* b; BrFluid last; std::vector<BrEmitter> em; std::vector<NxFluidEmitter*> emh; };

static void EmitterDesc(NxFluidEmitterDesc& d, const BrEmitter& e)
{
    d.relPose = Pose(e.pose); d.frameShape = NULL;
    d.type = e.type; d.shape = e.shape; d.maxParticles = e.maxParticles; d.flags = e.flags;
    d.dimensionX = e.dimX; d.dimensionY = e.dimY; d.randomPos = NxVec3(e.randomPos[0], e.randomPos[1], e.randomPos[2]);
    d.randomAngle = e.randomAngle; d.fluidVelocityMagnitude = e.velocity; d.rate = e.rate; d.particleLifetime = e.lifetime;
}

extern "C" void* Bridge_CreateFluid(void* bs, const BrFluid* p, const BrEmitter* e, unsigned ne)
{
    BScene* b = (BScene*)bs; if (!b) return NULL;
    Wait(b);
    NxFluidDesc fd;
    fd.maxParticles = p->maxParticles; fd.packetSizeMultiplier = p->packetSizeMultiplier;
    fd.restParticlesPerMeter = p->restParticlesPerMeter; fd.restDensity = p->restDensity;
    fd.kernelRadiusMultiplier = p->kernelRadiusMultiplier; fd.motionLimitMultiplier = p->motionLimitMultiplier;
    fd.collisionDistanceMultiplier = p->collisionDistanceMultiplier;
    fd.stiffness = p->stiffness; fd.viscosity = p->viscosity; fd.damping = p->damping;
    fd.externalAcceleration = NxVec3(p->externalAcceleration[0], p->externalAcceleration[1], p->externalAcceleration[2]);
    fd.restitutionForStaticShapes = p->staticRestitution; fd.dynamicFrictionForStaticShapes = p->staticAdhesion;   // 2.6 "adhesion" = 2.8 "dynamic friction"
    fd.restitutionForDynamicShapes = p->dynamicRestitution; fd.dynamicFrictionForDynamicShapes = p->dynamicAdhesion;
    fd.collisionResponseCoefficient = p->collisionResponse;
    fd.simulationMethod = p->simulationMethod; fd.collisionMethod = p->collisionMethod;
    fd.collisionGroup = (NxCollisionGroup)p->collisionGroup;
    fd.groupsMask.bits0 = p->groupsMask[0]; fd.groupsMask.bits1 = p->groupsMask[1];
    fd.groupsMask.bits2 = p->groupsMask[2]; fd.groupsMask.bits3 = p->groupsMask[3];
    fd.flags = (p->flags & (NX_FF_VISUALIZATION | NX_FF_DISABLE_GRAVITY | NX_FF_COLLISION_TWOWAY | NX_FF_ENABLED)) | NX_FF_HARDWARE;
    NxParticleData& w = fd.particlesWriteData;
    w.numParticlesPtr = p->numParticlesPtr;
    w.bufferPos = p->pos; w.bufferPosByteStride = p->posStride;
    w.bufferVel = p->vel; w.bufferVelByteStride = p->velStride;
    w.bufferLife = p->life; w.bufferLifeByteStride = p->lifeStride;
    w.bufferDensity = p->density; w.bufferDensityByteStride = p->densityStride;
    w.bufferId = p->id; w.bufferIdByteStride = p->idStride;
    w.bufferFlag = p->flag; w.bufferFlagByteStride = p->flagStride;
    for (unsigned i = 0; i < ne; i++) { NxFluidEmitterDesc ed; EmitterDesc(ed, e[i]); fd.emitters.pushBack(ed); }
    if (!fd.isValid()) { g_log("gpu: twin fluid descriptor is not valid for 2.8.4"); return NULL; }
    NxFluid* f = b->s->createFluid(fd);
    if (!f) { g_log("gpu: twin fluid creation failed"); return NULL; }
    if (!f->getFlag(NX_FF_HARDWARE)) { g_log("gpu: twin fluid was not placed on the GPU"); b->s->releaseFluid(*f); return NULL; }
    BFluid* bf = new BFluid(); bf->f = f; bf->b = b; bf->last = *p;
    bf->em.assign(e, e + ne);
    NxFluidEmitter** eh = f->getEmitters();
    for (unsigned i = 0; i < f->getNbEmitters(); i++) bf->emh.push_back(eh[i]);
    b->nFluids++;
    return bf;
}

static bool Diff3(const float* a, const float* b) { return a[0] != b[0] || a[1] != b[1] || a[2] != b[2]; }

extern "C" void Bridge_SyncFluid(void* h, const BrFluid* p, const BrEmitter* e, unsigned ne)
{
    BFluid* bf = (BFluid*)h; if (!bf) return;
    NxFluid* f = bf->f; BrFluid& l = bf->last;
    if (Diff3(p->externalAcceleration, l.externalAcceleration))
        f->setExternalAcceleration(NxVec3(p->externalAcceleration[0], p->externalAcceleration[1], p->externalAcceleration[2]));
    if (p->stiffness != l.stiffness && (f->getSimulationMethod() & NX_F_SPH)) f->setStiffness(p->stiffness);
    if (p->viscosity != l.viscosity && (f->getSimulationMethod() & NX_F_SPH)) f->setViscosity(p->viscosity);
    if (p->damping != l.damping) f->setDamping(p->damping);
    if (p->staticRestitution != l.staticRestitution) f->setRestitutionForStaticShapes(p->staticRestitution);
    if (p->staticAdhesion != l.staticAdhesion) f->setDynamicFrictionForStaticShapes(p->staticAdhesion);
    if (p->dynamicRestitution != l.dynamicRestitution) f->setRestitutionForDynamicShapes(p->dynamicRestitution);
    if (p->dynamicAdhesion != l.dynamicAdhesion) f->setDynamicFrictionForDynamicShapes(p->dynamicAdhesion);
    if (p->collisionResponse != l.collisionResponse) f->setCollisionResponseCoefficient(p->collisionResponse);
    if ((p->flags ^ l.flags) & NX_FF_ENABLED) f->setFlag(NX_FF_ENABLED, (p->flags & NX_FF_ENABLED) != 0);
    if ((p->flags ^ l.flags) & NX_FF_DISABLE_GRAVITY) f->setFlag(NX_FF_DISABLE_GRAVITY, (p->flags & NX_FF_DISABLE_GRAVITY) != 0);
    l = *p;
    for (unsigned i = 0; i < ne && i < bf->emh.size() && i < bf->em.size(); i++) {
        NxFluidEmitter* x = bf->emh[i]; BrEmitter& o = bf->em[i]; const BrEmitter& n = e[i];
        if (memcmp(n.pose, o.pose, sizeof n.pose)) x->setGlobalPose(Pose(n.pose));
        if (Diff3(n.randomPos, o.randomPos)) x->setRandomPos(NxVec3(n.randomPos[0], n.randomPos[1], n.randomPos[2]));
        if (n.randomAngle != o.randomAngle) x->setRandomAngle(n.randomAngle);
        if (n.velocity != o.velocity) x->setFluidVelocityMagnitude(n.velocity);
        if (n.rate != o.rate) x->setRate(n.rate);
        if (n.lifetime != o.lifetime) x->setParticleLifetime(n.lifetime);
        if ((n.flags ^ o.flags) & NX_FEF_ENABLED) x->setFlag(NX_FEF_ENABLED, (n.flags & NX_FEF_ENABLED) != 0);
        o = n;
    }
}

extern "C" void Bridge_ReleaseFluid(void* bs, void* h)
{
    BScene* b = (BScene*)bs; BFluid* bf = (BFluid*)h; if (!b || !bf) return;
    Wait(b);
    b->s->releaseFluid(*bf->f); b->nFluids--;
    delete bf;
}

extern "C" int Bridge_FluidBounds(void* h, float* bb)
{
    BFluid* bf = (BFluid*)h; if (!bf) return 0;
    NxBounds3 w; bf->f->getWorldBounds(w);
    bb[0] = w.min.x; bb[1] = w.min.y; bb[2] = w.min.z; bb[3] = w.max.x; bb[4] = w.max.y; bb[5] = w.max.z;
    return 1;
}

extern "C" unsigned Bridge_FluidParticles(void* h)
{
    BFluid* bf = (BFluid*)h;
    return bf && bf->last.numParticlesPtr ? *bf->last.numParticlesPtr : 0;
}

extern "C" void Bridge_Simulate(void* bs, float dt)
{
    BScene* b = (BScene*)bs; if (!b) return;
    Wait(b);
    b->s->simulate(dt); b->s->flushStream(); b->simulating = true;
}

extern "C" double Bridge_Fetch(void* bs)
{
    BScene* b = (BScene*)bs; if (!b || !b->simulating) return 0;
    LONGLONG t0 = Now();
    b->s->fetchResults(NX_RIGID_BODY_FINISHED, true); b->simulating = false;
    return (Now() - t0) * g_qpcMs;
}

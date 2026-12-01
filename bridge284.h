// GPU fluid bridge: C interface between the shim (PhysXLoader.cpp), the 2.6.4 side
// (mirror264.cpp, compiled against the 2.6.4 SDK headers) and the 2.8.4 GPU side
// (bridge284.cpp, compiled against the 2.8.4 SDK headers). Only plain C types
// cross these lines, so the two SDK versions never meet in one translation unit.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*BridgeLogFn)(const char* fmt, ...);

// Fluid parameters (values are identical between 2.6.4 and 2.8.4; flag bits too).
typedef struct BrFluid {
    unsigned maxParticles, packetSizeMultiplier, simulationMethod, collisionMethod, flags, collisionGroup;
    unsigned groupsMask[4];
    float restParticlesPerMeter, restDensity, kernelRadiusMultiplier, motionLimitMultiplier, collisionDistanceMultiplier;
    float stiffness, viscosity, damping, externalAcceleration[3];
    float staticRestitution, staticAdhesion, dynamicRestitution, dynamicAdhesion, collisionResponse;
    // the game's particle write buffers (2.8.4 writes straight into them)
    unsigned* numParticlesPtr;
    float* pos;  unsigned posStride;
    float* vel;  unsigned velStride;
    float* life; unsigned lifeStride;
    float* density; unsigned densityStride;
    unsigned* id; unsigned idStride;
    unsigned* flag; unsigned flagStride;
} BrFluid;

typedef struct BrEmitter {
    float pose[12];       // world pose: 3x3 rotation (row-major) then translation
    unsigned type, shape, maxParticles, flags;
    float dimX, dimY, randomPos[3], randomAngle, velocity, rate, lifetime;
} BrEmitter;

enum { BR_BOX = 1, BR_SPHERE, BR_CAPSULE, BR_CONVEX, BR_TRIMESH, BR_PLANE };
enum { BR_SF_DRAIN = 1, BR_SF_TWOWAY = 2 };
typedef struct BrShape {
    unsigned type;
    float pose[12];       // local pose in the actor
    float dims[4];        // box half extents | sphere radius | capsule radius, height | plane normal xyz, d
    const void* meshKey;  // the 2.6.4 mesh, for the cooked-mesh cache
    const float* verts; unsigned nv;
    const unsigned* tris; unsigned nt;
    unsigned group, flags;
} BrShape;

// ---- bridge284.cpp (PhysX 2.8.4, GPU)
int   Bridge_Init(BridgeLogFn log);
void* Bridge_CreateScene(const float* gravity, float maxTimestep, unsigned maxIter, unsigned method, const unsigned* groupCollision /*[32] bitmasks*/,
                         const float* maxBounds /*6 or NULL*/, int boundsPlanes);
void  Bridge_ReleaseScene(void* bs);
void* Bridge_CreateActor(void* bs, int kinematic, const float* pose, const BrShape* shapes, unsigned n);
void  Bridge_MoveActor(void* ba, const float* pose);
void  Bridge_ReleaseActor(void* bs, void* ba);
void* Bridge_CreateFluid(void* bs, const BrFluid* f, const BrEmitter* e, unsigned ne);
void  Bridge_SyncFluid(void* bf, const BrFluid* f, const BrEmitter* e, unsigned ne);
void  Bridge_ReleaseFluid(void* bs, void* bf);
int   Bridge_FluidBounds(void* bf, float* bb /*min xyz, max xyz*/);
unsigned Bridge_FluidParticles(void* bf);
void  Bridge_Simulate(void* bs, float dt);
double Bridge_Fetch(void* bs);   // blocks; returns ms waited

// ---- mirror264.cpp (PhysX 2.6.4 side: the game's objects)
typedef void* (__fastcall *CreateFluidFn)(void* scene, void* edx, void* desc);
void  Gpu_SetLog(BridgeLogFn log);
void  Gpu_OnSceneCreated(void* scene264, const void* sceneDesc264);   // remembers maxBounds / boundsPlanes
void* Gpu_CreateFluid(void* scene264, void* edx, void* desc264, CreateFluidFn orig);  // NULL = not bridged (use CPU)
void  Gpu_BeforeReleaseFluid(void* scene264, void* fluid264);
void  Gpu_BeforeReleaseScene(void* scene264);
void  Gpu_ReleaseAll(void);   // PhysXCore 2.6.4 went away: drop all twins without touching 2.6.4 objects
void  Gpu_OnSimulate(void* scene264, float dt);
void  Gpu_OnFetched(void* scene264);
int   Gpu_WorldBounds(void* fluid264, void* bounds264);
int   Gpu_IsBridged(void* fluid264);

// diagnostics
void  Mirror_DumpFluidDesc(const void* fluidDesc264, BridgeLogFn log);
void* Mirror_FluidEmitter(void* fluid264, unsigned index);
void  Mirror_NoteCpuFluid(const void* fluidDesc264);
void  Mirror_LogCpuBuffers(BridgeLogFn log);
#ifdef __cplusplus
}
#endif

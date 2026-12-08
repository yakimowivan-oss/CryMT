// CryMT: the z-prepass geometry voxelized into the grids (RunVoxelGeometry).
// A C++ raw string literal: D3D12Backend.cpp / BendSss.h include it as kVoxGeomShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
cbuffer VoxGeom : register(b13)
{
    float4 grid;  // xyz the grid's first cell, w cells per axis
    float4 job;   // x axis, y frame stamp, z opacity, w < -0.5: signed face normal (-1 or -2)
};
RWTexture3D<uint> occupancy : register(u0);
RWTexture3D<uint> normAccPos : register(u2);
RWTexture3D<uint> normAccNeg : register(u3);

void voxelize(float4 pos : SV_Position, bool isFront : SV_IsFrontFace)
{
    int n = (int)grid.w;
    int axis = (int)job.x;
    float3 p3 = axis == 0 ? float3(pos.z * n, pos.x, pos.y) : axis == 1 ? float3(pos.x, pos.z * n, pos.y) : float3(pos.x, pos.y, pos.z * n);
    float3 nRaw = cross(ddx(p3), ddy(p3));
    int3 uvw = int3((int)pos.x, (int)pos.y, (int)(pos.z * n));
    // The first and last slice along the projection are left out: vertex shaders that pin depth to a plane (far
    // geometry and sky at the far plane, shadow pancaking at the near) put whole faces there, a wall of cells at the
    // grid's edge (the user: a cube like a sky dome around the camera in the Num2 view, walls at the voxels' reach).
    if (any(uvw < 0) || any(uvw >= n) || uvw.z == 0 || uvw.z == n - 1)
        return;
    int3 local = axis == 0 ? int3(uvw.z, uvw.x, uvw.y) : axis == 1 ? int3(uvw.x, uvw.z, uvw.y) : uvw;
    int3 cell = (int3)grid.xyz + local;
    int3 t = (cell % n + n) % n;
    uint old;
    InterlockedMax(occupancy[t], (uint)job.y * 256 + (uint)(saturate(job.z) * 255), old); // the most opaque of a frame
    if (job.w < -0.5 && dot(nRaw, nRaw) > 1e-10)
    {
        float normalSign = job.w < -1.5 ? -1.0 : 1.0;
        float3 N = normalize(nRaw) * (isFront ? 1.0 : -1.0) * normalSign;
        uint3 q = (uint3)round(saturate(N * 0.5 + 0.5) * 254.0) + 1u;
        uint packed = (((uint)job.y & 255u) << 24) | (q.x << 16) | (q.y << 8) | q.z;
        if (dot(N, float3(0.612, 0.517, 0.598)) >= 0)
            InterlockedMax(normAccPos[t], packed, old);
        else
            InterlockedMax(normAccNeg[t], packed, old);
    }
}
)CRYMT"

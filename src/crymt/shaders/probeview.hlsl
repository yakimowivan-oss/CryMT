// CryMT: debug visualisation of GI v2 probes (Device::RunProbeView).
// A C++ raw string literal: D3D12Backend.cpp includes it as kProbeViewShader (tools\prof\shader_check.py compiles it with fxc).
R"CRYMT(
cbuffer ProbeViewConstants : register(b0)
{
    row_major float4x4 worldToView;
    float4 toWorldX;
    float4 toWorldY;
    float4 toWorldZ;
    float4 projParams; // m_giProj[0], m_giProj[5], nearZ, hasHiz
    float4 params;     // cascade, depthMode, 0, 0
    float4 screenSize; // backW, backH, depthW, depthH
};
Texture2D<float4> probeTex : register(t0);
Texture2D<float4> probeDepthTex : register(t1);
Texture2D<float> sceneDepth : register(t2);
SamplerState pointClamp : register(s0);
SamplerState linearClamp : register(s1);

static const int3 kProbeN = int3(32, 32, 16);
static const float2 kProbeAtlas = float2(1024 * 5, 1152);
static const float2 kProbeDepthAtlas = float2(4864, 2048);

float CascadeSpacing(int c) { return 0.5 * (1 << c); }
int3 ProbeOrigin(int c) { return (int3)floor(float3(toWorldX.w, toWorldY.w, toWorldZ.w) / CascadeSpacing(c)) - kProbeN / 2; }
int2 ProbeTile(int slot, int c) { return int2(slot & 127, slot >> 7) * 8 + int2(1024 * c, 0); }
int2 ProbeDepthTile(int slot, int c, bool hiRes0)
{
    if (c == 0 && hiRes0)
        return int2(slot & 127, slot >> 7) * 14;
    const int2 base = c == 0 ? int2(1792, 1024) : c < 4 ? int2(1792 + (c - 1) * 1024, 0) : int2(2816, 1024);
    return int2(slot & 127, slot >> 7) * 8 + base;
}
int2 ProbeStateTexel(int slot, int c) { return int2(1024 * c + (slot & 127), 1024 + (slot >> 7)); }
int2 ProbeOffsetTexel(int slot, int c) { return int2(1024 * c + 128 + (slot & 127), 1024 + (slot >> 7)); }

float2 OctEncode(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    const float2 s = float2(n.x >= 0 ? 1.0 : -1.0, n.y >= 0 ? 1.0 : -1.0);
    return n.z >= 0 ? n.xy : (1.0 - abs(n.yx)) * s;
}

float SceneDistance(float2 screenPos)
{
    if (projParams.w > 0.5)
    {
        int2 hp = clamp(int2(screenPos * screenSize.zw / screenSize.xy), int2(0, 0), int2(screenSize.zw) - 1);
        float h = sceneDepth.Load(int3(hp, 0));
        return h > 1e-6 ? projParams.z / h : 1e9;
    }
    float d = sceneDepth.SampleLevel(pointClamp, screenPos / screenSize.xy, 0);
    return d > 0.0 ? d : 1e9;
}

struct VsSphereOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float dist : TEXCOORD1;
    float R : TEXCOORD2;
    float stateW : TEXCOORD3;
    float hot : TEXCOORD4;
    float offLen : TEXCOORD5;
    nointerpolation uint slot : TEXCOORD6;
};

VsSphereOut vsSphere(uint vid : SV_VertexID, uint slot : SV_InstanceID)
{
    VsSphereOut o = (VsSphereOut)0;
    const int c = (int)params.x;
    const float sp = CascadeSpacing(c);
    const int3 origin = ProbeOrigin(c);
    const int3 s = int3(slot % kProbeN.x, (slot / kProbeN.x) % kProbeN.y, slot / (kProbeN.x * kProbeN.y));
    const int3 wc = origin + ((s - origin) & (kProbeN - 1));
    const float4 state = probeTex.Load(int3(ProbeStateTexel(slot, c), 0));
    if (state.w < 1.0 || any(state.xyz != float3(wc & 1023)))
        return o;
    const float4 offsetHot = probeTex.Load(int3(ProbeOffsetTexel(slot, c), 0));
    const float3 P = (wc + 0.5) * sp + offsetHot.xyz;
    const float3 V = mul(float4(P, 1.0), worldToView).xyz;
    const float dist = -V.z;
    if (dist < 0.35 || dist > sp * 16.0)
        return o;
    if (abs(V.x * projParams.x) > dist * 1.35 || abs(V.y * projParams.y) > dist * 1.35)
        return o;
    static const float2 kQuad[6] = {float2(-1, -1), float2(1, -1), float2(1, 1), float2(-1, -1), float2(1, 1), float2(-1, 1)};
    const float2 quv = kQuad[vid];
    const float R = clamp(sp * 0.08, 0.035, 0.28);
    const float3 Vp = V + float3(quv.x * R, quv.y * R, 0.0);
    const float wClip = max(-Vp.z, 0.05);
    o.pos = float4(Vp.x * projParams.x, Vp.y * projParams.y, max(wClip - projParams.z, 0.0), wClip);
    o.uv = quv;
    o.dist = dist;
    o.R = R;
    o.stateW = state.w;
    o.hot = offsetHot.w;
    o.offLen = length(offsetHot.xyz) / sp;
    o.slot = slot;
    return o;
}

float4 psSphere(VsSphereOut i) : SV_Target
{
    const float r2 = dot(i.uv, i.uv);
    if (r2 > 1.0)
        discard;
    const float3 nv = float3(i.uv.x, i.uv.y, sqrt(1.0 - r2));
    const float sphereZ = i.dist - nv.z * i.R;
    if (sphereZ > SceneDistance(i.pos.xy) + 0.03)
        discard;
    const int c = (int)params.x;
    const float sp = CascadeSpacing(c);
    const float3 nw = normalize(float3(dot(nv, toWorldX.xyz), dot(nv, toWorldY.xyz), dot(nv, toWorldZ.xyz)));
    const float2 oct = OctEncode(nw) * 0.5 + 0.5;
    float3 col;
    if (params.y < 0.5)
    {
        const float4 p = probeTex.SampleLevel(linearClamp, (ProbeTile(i.slot, c) + 1.0 + oct * 6.0) / kProbeAtlas, 0);
        col = sqrt(max(p.rgb, 0.0) / (1.0 + max(p.rgb, 0.0)));
        if (i.stateW > 1.4)
            col = r2 > 0.65 ? float3(1.0, 0.15, 0.1) : lerp(col, float3(0.65, 0.08, 0.08), 0.35);
        else if (i.hot > 0.5 && r2 > 0.78)
            col = float3(1.0, 0.9, 0.2);
        if (i.offLen > 0.05 && r2 < 0.06)
            col = float3(0.2, 1.0, 0.35);
    }
    else
    {
        const bool hiRes0 = (c == 0) && (params.z > 0.5);
        const float2 m = probeDepthTex.SampleLevel(linearClamp, (ProbeDepthTile(i.slot, c, hiRes0) + 1.0 + oct * (hiRes0 ? 12.0 : 6.0)) / kProbeDepthAtlas, 0).xy;
        const float maxD = 1.5 * 1.7320508 * sp;
        col = saturate(m.x / maxD).xxx;
        if (i.stateW > 1.4 && r2 > 0.65)
            col = float3(1.0, 0.15, 0.1);
    }
    if (r2 > 0.92)
        col *= 0.65;
    return float4(col, 1.0);
}

struct VsLineOut
{
    float4 pos : SV_Position;
    float3 col : TEXCOORD0;
    float dist : TEXCOORD1;
};

VsLineOut vsLine(uint vid : SV_VertexID, uint slot : SV_InstanceID)
{
    VsLineOut o = (VsLineOut)0;
    const int c = (int)params.x;
    const float sp = CascadeSpacing(c);
    const int3 origin = ProbeOrigin(c);
    const int3 s = int3(slot % kProbeN.x, (slot / kProbeN.x) % kProbeN.y, slot / (kProbeN.x * kProbeN.y));
    const int3 wc = origin + ((s - origin) & (kProbeN - 1));
    const float4 state = probeTex.Load(int3(ProbeStateTexel(slot, c), 0));
    if (state.w < 1.0 || any(state.xyz != float3(wc & 1023)))
        return o;
    const float4 offsetHot = probeTex.Load(int3(ProbeOffsetTexel(slot, c), 0));
    if (length(offsetHot.xyz) < 0.03 * sp)
        return o;
    const float3 P0 = (wc + 0.5) * sp;
    const float3 P = vid == 0 ? P0 : P0 + offsetHot.xyz;
    const float3 V = mul(float4(P, 1.0), worldToView).xyz;
    const float dist = -V.z;
    if (dist < 0.35 || dist > sp * 16.0)
        return o;
    o.pos = float4(V.x * projParams.x, V.y * projParams.y, max(dist - projParams.z, 0.0), dist);
    o.col = vid == 0 ? float3(0.2, 0.7, 1.0) : float3(0.2, 1.0, 0.35);
    o.dist = dist;
    return o;
}

float4 psLine(VsLineOut i) : SV_Target
{
    if (i.dist > SceneDistance(i.pos.xy) + 0.05)
        discard;
    return float4(i.col, 1.0);
}
)CRYMT"

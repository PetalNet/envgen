#pragma once

/**
 * HLSL for paving that has been through some winters, shared by the ground's paved class and the asphalt of roads:
 * cracks at three sizes, crazing, potholes, squares cut
 * out and mended, sealant, weeds, and a rim that crumbles into loose stone and soil. All from position in metres, so no
 * picture repeats. How worn a stretch is varies over tens of metres. Every number is a prior.
 *
 * `wear.Dent` is the shape, and everything follows it: the geometry is displaced by it, `wear.Tilt` is its slope for the
 * normal, and `wear.Broken` is where the asphalt is gone and the stone under it shows. `wear.Paving` is the colour.
 */
inline const TCHAR* EnvGenPavingWear = TEXT(R"HLSL(struct FWear {
float H1(float2 q) { return frac(sin(dot(q,float2(127.1,311.7)))*43758.5453); }
float VN(float2 q) { float2 i=floor(q), f=frac(q); f=f*f*(3.0-2.0*f);
 return lerp(lerp(H1(i),H1(i+float2(1,0)),f.x),lerp(H1(i+float2(0,1)),H1(i+float2(1,1)),f.x),f.y); }
// Metres to the nearest crack between irregular plates about `size` across.
float Plates(float2 p, float size) {
 float2 q=p/size, c=floor(q), w=q-c; float a=8.0, b=8.0;
 for (int y=-1; y<=1; y++) for (int x=-1; x<=1; x++) {
  float2 g=float2(x,y); float d=length(g+float2(H1(c+g),H1(c+g+17.3))-w);
  if (d<a) { b=a; a=d; } else if (d<b) b=d; }
 return (b-a)*size*0.5; }
// Clods and hollows of bare earth, in cm.
float Lumps(float2 p) { return (VN(p/0.95+3.0)-0.5)*4.5+(VN(p/0.34+8.0)-0.5)*2.2; }
// How far feet and wheels have pushed the earth here, in cm; `at` is from the corner of the map of marks, in cm.
float Pressed(Texture2D marks, SamplerState how, float2 at) { float2 uv=at/3200.0; if (any(uv<=0.0)||any(uv>=1.0)) return 0.0;
 return (marks.SampleLevel(how,uv,0).r-128.0/255.0)*14.0; }
// How far gone the paving is// Mud that has dried in a hollow shrinks into plates with curled edges, split apart a finger wide at most. 0 whole, 1 open.
float Dried(float2 p, float basin) { float where=smoothstep(0.42,0.62,VN(p/3.7+17.0)*0.75+saturate(basin/3.0)*0.45); if (where<=0.0) return 0.0;
 float2 q=p+(float2(VN(p/0.09+2.0),VN(p/0.09+31.0))-0.5)*0.045; float wide=0.006*where*(0.4+1.2*VN(p/0.25+6.0));
 return where*max(1.0-smoothstep(wide*0.4,wide+0.003,Plates(q,0.17)),0.55*(1.0-smoothstep(wide*0.2,wide*0.5+0.002,Plates(q+5.0,0.065)))); }
// How far gone the paving is, 0 to 1: some stretches are nearly new and others past mending.
float Age(float2 p) { return smoothstep(0.24,0.68,VN(p/27.0+5.0)*0.58+VN(p/8.3+2.0)*0.42); }
// One pothole or none in each cell of a turned grid. x: depth in metres, y: 1 at its rim falling to 0 at twice its reach.
float2 HoleIn(float2 p, float cell, float turn, float most) {
 float2 t=float2(p.x*cos(turn)-p.y*sin(turn),p.x*sin(turn)+p.y*cos(turn))/cell+turn*7.0;
 float2 id=floor(t); float2 at=lerp(float2(0.3,0.3),float2(0.7,0.7),float2(H1(id+1.7),H1(id+9.2)));
 float2 off=(t-id-at)*cell; float size=H1(id+4.4); float r=most*lerp(0.22,1.0,size*size);
 off.x*=lerp(0.6,1.15,H1(id+6.1));
 float bad=Age(p); if (H1(id+3.3)>(most>0.3?0.62:0.34)*bad) return float2(0,0);
 float wander=(VN(p/(r*0.85)+id)-0.5)*0.85+(VN(p/0.055)-0.5)*0.22;
 float d=length(off)/(r*(1.0+wander));
 float floor_=0.75+0.5*VN(p/0.11+3.0);
 return float2(lerp(0.022,0.075,H1(id+8.8))*floor_*(1.0-smoothstep(0.70,1.0,d)),1.0-smoothstep(0.9,2.0,d)); }
float2 Hole(float2 p) { float2 a=HoleIn(p,3.1,0.5,0.42), b=HoleIn(p,2.3,1.9,0.21); return float2(max(a.x,b.x),max(a.y,b.y)); }
// Out of true at three sizes, so no crack runs straight.
float2 Bend(float2 p) { return p+(float2(VN(p/1.4+3.0),VN(p/1.4+41.0))-0.5)*0.9+(float2(VN(p/0.31+7.0),VN(p/0.31+23.0))-0.5)*0.16+(float2(VN(p/0.07),VN(p/0.07+9.0))-0.5)*0.03; }
// Cracks: long ones between big plates, shorter ones branching off, and crazing where it is about to break up.
// x: how open, 0 to 1. y: metres to the nearest long crack. z: how far a crew has run sealant over it.
float3 Cracks(float2 p, float age, float craze, float pixel) {
 float sealed=smoothstep(0.66,0.72,VN(p/9.0+9.0)); if (age<0.1 && craze<0.1) return float3(0,9,sealed);
 float2 bent=Bend(p); float runs=smoothstep(0.38,0.5,VN(p/1.2+13.0)), aged=smoothstep(0.12,0.5,age);
 float edge=Plates(bent,3.6), wide=lerp(0.003,0.011,VN(p/0.5+8.0)*aged);
 float crack=(1.0-smoothstep(wide*0.5,wide+pixel,edge))*saturate(2.5*wide/pixel)*runs*aged;
 if (age>0.3) { float twig=Plates(bent+3.0,1.15), thin=0.0022+0.003*VN(p/0.3);
  crack=max(crack,0.85*(1.0-smoothstep(thin*0.5,thin+pixel,twig))*saturate(2.5*thin/pixel)*smoothstep(0.45,0.6,VN(p/0.9+3.0))*smoothstep(0.35,0.8,age)); }
 if (craze>0.05) { float web=Plates(p+(float2(VN(p/0.21),VN(p/0.21+5.0))-0.5)*0.22+(float2(VN(p/0.05),VN(p/0.05+5.0))-0.5)*0.03,0.21), gap=0.0045*craze*(0.3+1.1*VN(p/0.13+4.0));
  crack=max(crack,(1.0-smoothstep(gap*0.4,gap+pixel,web))*saturate(2.5*gap/pixel)*smoothstep(0.35,0.8,craze+0.9*(VN(p/0.33)-0.5))); }
 return float3(crack,runs>0.0?edge:9.0,sealed); }
float Craze(float2 p, float age, float halo) { return max(halo,smoothstep(0.70,0.85,age*0.6+0.4*VN(p/2.9+51.0))); }
// How far the rim has given way, 0 to 1 and over: ragged at every size from a stride to a finger.
float Ragged(float2 p, float share) { return (1.0-smoothstep(0.50,0.98,share))+0.55*(VN(p/0.33+15.0)-0.5)+0.28*(VN(p/0.08+1.0)-0.5)+0.5*(VN(p/2.7+77.0)-0.5); }
// Where the asphalt is gone and the stone it was laid on shows, 0 to 1.
float Broken(float2 p, float share) { return max(smoothstep(0.004,0.014,Hole(p).x),smoothstep(0.52,0.60,Ragged(p,share))); }
// How far the surface lies below where it was laid, in metres.
float Dent(float2 p, float share, float pixel) {
 float2 hole=Hole(p); float age=Age(p); float3 crack=Cracks(p,age,Craze(p,age,hole.y),pixel);
 float gone=smoothstep(0.50,0.62,Ragged(p,share));
 // Crazed plates have rocked and settled, each a little differently.
 return max(max(hole.x,gone*0.022),crack.x*0.012*(1.0-0.75*crack.z))+0.004*age*VN(p/0.8+19.0); }
)HLSL") TEXT(R"HLSL(
float3 Paving(float3 grey, float2 p, float share, float pixel) {
 float2 hole=Hole(p); float age=Age(p), craze=Craze(p,age,hole.y); float3 cracks=Cracks(p,age,craze,pixel);
 float fine=saturate(0.008/max(pixel,0.0005)), grit=lerp(0.5,VN(p/0.011)*0.6+VN(p/0.027+4.0)*0.4,fine);
 // Weathered unevenly over many metres, pale where wheels polish it, dark where cars have dripped.
 float3 c=grey*(1.0+(VN(p/8.7+29.0)-0.5)*0.20+(VN(p/2.3)-0.5)*0.16+(VN(p/0.42+6.0)-0.5)*0.09)*(0.92+0.16*grit);
 // Oil and drips: a ragged pool with spots flung off it, never a neat oval.
 float2 dq=float2(p.x*0.6+p.y*0.8,p.y*0.6-p.x*0.8)+(float2(VN(p/0.19+3.0),VN(p/0.19+11.0))-0.5)*0.22; float drip=VN(dq/0.41)*0.62+VN(p/0.13+4.0)*0.26+VN(dq/0.037+8.0)*0.12;
 c*=lerp(1.0,0.60,smoothstep(0.60,0.80,drip)*smoothstep(0.42,0.68,VN(p/2.6)));
 // Squares cut out and filled with newer asphalt, never quite straight, sealed round the rim.
 float2 cell=floor(p/9.3); float2 half_=lerp(float2(0.5,0.35),float2(2.1,1.1),float2(H1(cell+2.2),H1(cell+5.5)));
 float ang=H1(cell+7.7)*0.5+0.4; float2 o=(p/9.3-cell-0.5)*9.3; o=float2(o.x*cos(ang)-o.y*sin(ang),o.x*sin(ang)+o.y*cos(ang));
 float2 e=half_-abs(o)+(float2(VN(p/0.5),VN(p/0.5+31.0))-0.5)*0.09; float inside=min(e.x,e.y), mended=step(H1(cell+3.1),0.42);
 c=lerp(c,grey*0.66*(0.92+0.16*grit)*(0.93+0.14*VN(p/1.1)),mended*smoothstep(-pixel,pixel,inside)*0.85);
 c*=1.0-0.42*mended*(1.0-smoothstep(0.02,0.035+pixel,abs(inside+0.01)));
 // Sealant is a soft black band; an open crack is dark because it is deep and holds dirt.
 float aged=smoothstep(0.12,0.5,age), band=(0.022+0.02*VN(p/0.2))*cracks.z;
 c=lerp(c,grey*0.30,(1.0-smoothstep(band*0.8,band+pixel,cracks.y))*cracks.z*aged*0.85);
 c*=1.0-0.16*aged*(1.0-smoothstep(0.0,0.09,cracks.y));
 c=lerp(c,float3(0.045,0.038,0.030),cracks.x*(1.0-0.7*cracks.z)*0.85);
 // Weeds take hold in open cracks, in stretches.
 float weed=smoothstep(0.52,0.70,VN(p/5.0+61.0))*(1.0-cracks.z)*aged*smoothstep(0.4,0.6,VN(p/0.23+2.0))*(1.0-smoothstep(0.004,0.012+0.03*VN(p/0.06),cracks.y))*saturate(0.06/pixel);
 c=lerp(c,float3(0.052,0.074,0.024)*(0.45+1.1*grit),weed);
 // Soil trodden and washed in from beside it lies thickest at the rim and in the low places.
 float silt=smoothstep(0.30,0.95,Ragged(p,share)+0.25*(grit-0.5)+0.35*hole.y*VN(p/0.4+12.0));
 return lerp(c,float3(0.165,0.130,0.090)*(0.7+0.6*grit),silt*0.6); }
// The stone under the asphalt: damp and shaded at the foot of a hole's wall, paler where it is swept dry.
float3 Under(float3 stone, float2 p) { float deep=Hole(p).x;
 float worn=dot(stone,float3(0.2126,0.7152,0.0722)); stone=lerp(float3(worn,worn,worn),stone,0.45)*float3(0.62,0.60,0.57); // Crushed road base, tarred and dirty, not beach sand.
 return stone*lerp(1.0,0.62,smoothstep(0.012,0.05,deep))*(0.82+0.36*VN(p/0.6+8.0)); }
// The tilt of the broken surface: across and along, to add to the normal.
float2 Tilt(float2 p, float share, float pixel) { float s=max(0.006,pixel*1.5); float h=Dent(p,share,pixel);
 return clamp(float2(Dent(p+float2(s,0),share,pixel)-h,Dent(p+float2(0,s),share,pixel)-h)/s,-1.8,1.8)*saturate(0.05/pixel); }
};
FWear wear;
)HLSL");

/** How deep a road's own surface can be sunk, and the ground's whole range of displacement with where rest lies in it. */
constexpr float EnvGenPavingDepthCm = 10.f;
constexpr float EnvGenGroundRangeCm = 24.f;
constexpr float EnvGenGroundRest = 0.55f;

/** Where the basin map lies in the world, for materials that find their place by world position: origin X and Y, and width, in cm, then the depth its white stands for. */
inline FVector4d EnvGenBasinFrame(0, 0, 1, 10);

/** HLSL: how far, in cm, the water has drawn down from brimming in a hollow, for `Puddles` from 0 to 1. */
inline const TCHAR* const EnvGenWaterDown = TEXT("lerp(11.0,1.1,Puddles)");

/** The view of the paving at a pixel, from the input `Here`: place and pixel size, in metres. */
inline const TCHAR* EnvGenPavingView = TEXT(R"HLSL(
float2 p=Here.xy*0.01;
float pixel=max(sqrt(length(ddx(p))*length(ddy(p))),0.0005);
)HLSL");

/**
 * HLSL for concrete that has been walked and driven on, after EnvGenPavingWear, which it draws on: slabs that weather
 * apart, tooled joints with chipped arrises, a broomed skin of cement worn through to its stones, cracks that end at
 * the slab's edge, dirt and moss in the joints. `s` is the place in slabs, `sx` and `sy` how it changes a metre along x and y.
 */
inline const TCHAR* EnvGenSlabWear = TEXT(R"HLSL(struct FSlab : FWear {
// Which slab: a number for each, the same whichever vertex it is reckoned from.
float Which(float2 s) { float2 id=floor(s); return H1(id-16.0*floor(id/16.0)+2.0); }
float Edge(float2 s, float size) { float2 j=(0.5-abs(frac(s)-0.5))*size; return min(j.x,j.y); }
// Metres to a crack that has run across a slab; it stops at the slab's joints. One slab in four has gone.
float Crack(float2 p, float2 s) { if (frac(Which(s)*7.31)<0.74) return 9.0;
 return Plates(Bend(p),2.6)+0.05*(1.0-smoothstep(0.30,0.42,VN(p/0.9+13.0))); }
// Where the skin of cement has worn or frosted off and the stones in it show, 0 to 1.
float Worn(float2 p, float2 s) { return smoothstep(0.50,0.66,VN(p/3.1+4.0)*0.42+VN(p/0.62+9.0)*0.27+VN(p/0.11)*0.19+VN(p/0.024)*0.12+(frac(Which(s)*3.7)-0.5)*0.16); }
// Bites out of the arris where slabs have knocked together, 0 to 1.
float Chip(float2 p, float edge) { return smoothstep(0.0,0.10,(VN(p/0.19+21.0)*0.6+VN(p/0.045+2.0)*0.4-0.60)*smoothstep(0.35,0.65,VN(p/1.9+33.0))-edge*1.6); }
// How far below its laid face the surface is, in metres.
float Sink(float2 p, float2 s, float size, float pixel) {
 float edge=Edge(s,size), soft=max(pixel,0.0015), crack=Crack(p,s);
 float d=0.009*(1.0-smoothstep(0.002,0.011+soft,edge))+0.008*Chip(p,edge);
 d=max(d,0.007*(1.0-smoothstep(0.0010,0.0032+soft,crack)));
 // Drawn over with a broom while wet: fine ridges across the slab, gone where it has worn.
 float worn=Worn(p,s); [branch] if (pixel<0.004) { float2 at=s*size; d+=0.00035*(1.0-worn)*saturate(1.6-pixel/0.0025)*VN(float2(at.x/0.11,at.y/0.0042)); }
 return d+0.0016*worn; }
float2 Slope(float2 p, float2 s, float2 sx, float2 sy, float size, float pixel) {
 float e=max(0.0012,pixel); float h=Sink(p,s,size,pixel);
 return clamp(float2(Sink(p+float2(e,0),s+sx*e,size,pixel)-h,Sink(p+float2(0,e),s+sy*e,size,pixel)-h)/e,-1.2,1.2)*saturate(0.03/pixel); }
// `cement` and `stones` are the two scans over their own means, so the colour laid stays the colour seen.
float4 Look(float3 laid, float3 cement, float3 stones, float2 p, float2 s, float size, float pixel) {
 float which=Which(s), edge=Edge(s,size), worn=Worn(p,s), crack=Crack(p,s), chip=Chip(p,edge);
 float3 c=laid*(0.80+0.30*which)*lerp(float3(1,1,1),float3(1.05,1.0,0.92),frac(which*5.3));
 c*=lerp(clamp(1.0+(cement-1.0)*1.25,0.35,1.7),clamp(stones,0.30,2.2)*0.80,max(worn*0.85,chip));
 // Weathered over metres, darker where water runs off it and leaves lie, tyres and feet, drips and gum.
 c*=(0.80+0.40*VN(p/2.7+11.0))*(0.90+0.20*VN(p/0.51+3.0));
 float stain=smoothstep(0.55,0.85,VN(p/1.15+71.0)*0.7+VN(p/0.21+5.0)*0.3); c*=lerp(float3(1,1,1),float3(0.70,0.66,0.58),stain*0.8);
 c*=1.0-0.35*smoothstep(0.80,0.90,VN(p/0.16+41.0))*smoothstep(0.5,0.7,VN(p/2.2+8.0));
 // Dirt washes into the joints and lies along them, in places with moss.
 float silt=(1.0-smoothstep(0.0,0.02+0.16*VN(p/0.55+5.0)*VN(p/0.09+1.0),edge));
 c=lerp(c,float3(0.120,0.098,0.070)*(0.6+0.8*VN(p/0.012)),silt*0.62);
 float moss=silt*smoothstep(0.52,0.72,VN(p/2.3+17.0))*smoothstep(0.35,0.6,VN(p/0.05));
 c=lerp(c,float3(0.050,0.066,0.022)*(0.5+VN(p/0.009)),moss*0.8);
 float gap=1.0-smoothstep(0.0015,0.0045+pixel,edge); gap*=min(1.0,0.006/pixel+0.15);
 float split=(1.0-smoothstep(0.0008,0.0022+pixel,crack))*min(1.0,0.004/pixel+0.08);
 c*=1.0-0.10*(1.0-smoothstep(0.0,0.05,crack));
 c=lerp(c,float3(0.040,0.034,0.026),max(gap,split)*0.85);
 return float4(c,saturate(0.88+0.06*worn-0.10*stain)); }
};
FSlab slab;
)HLSL");

/** Where a pixel of concrete lies: on the slab's face, or along the side of a kerb. From `Here`, `N`, `Laid` (its y the slab's size) and `Slab`. */
inline const TCHAR* EnvGenSlabPlace = TEXT(R"HLSL(
bool top=abs(N.z)>0.7; float2 p=(top?Here.xy:float2(dot(Here.xy,float2(-N.y,N.x)),Here.z))*0.01;
float2 px=ddx(p), py=ddy(p); float pixel=max(sqrt(length(px)*length(py)),0.0005);
bool laid=top&&Laid.y>0; float size=laid?Laid.y:1.5; float2 s=laid?Slab.xy:float2(p.x/1.5,top?p.y/1.5:0.5);
)HLSL");

#ifndef PSP_SHADOW_CLIP_H
#define PSP_SHADOW_CLIP_H

// Small, allocation-free decal clipper. Interpolate positions and UV together
// so the result remains on the receiver triangle, including sloping surfaces.
struct PspShadowPoint { float x,y,z,u,v; };
inline int psp_shadow_clip_triangle(const PspShadowPoint in[3], PspShadowPoint out[8])
{
    PspShadowPoint a[8],b[8];
    for (int i=0;i<3;++i) a[i]=in[i];
    int count=3;
    for (int plane=0;plane<4 && count;++plane) {
        int n=0;
        for (int i=0;i<count;++i) {
            const PspShadowPoint& p=a[i];
            const PspShadowPoint& q=a[(i+1)%count];
            float pd=plane<2 ? p.u : p.v;
            float qd=plane<2 ? q.u : q.v;
            if (plane&1) { pd=1.0f-pd; qd=1.0f-qd; }
            bool pi=pd>=0.0f, qi=qd>=0.0f;
            if (pi) { if(n>=8) return 0; b[n++]=p; }
            if (pi!=qi) {
                float t=pd/(pd-qd);
                PspShadowPoint r={p.x+(q.x-p.x)*t,p.y+(q.y-p.y)*t,p.z+(q.z-p.z)*t,
                                  p.u+(q.u-p.u)*t,p.v+(q.v-p.v)*t};
                if(n>=8) return 0;
                b[n++]=r;
            }
        }
        count=n;
        for(int i=0;i<count;++i) a[i]=b[i];
    }
    for(int i=0;i<count;++i) out[i]=a[i];
    return count;
}
#endif

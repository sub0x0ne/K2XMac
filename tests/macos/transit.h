// Transit — synthetic texture sources and indexed meshes. All rasterization,
// layer multiplication, depth rejection and blending happen via the guest FIFO.
#pragma once
namespace transit {
constexpr float tau=6.28318530718f, cx=640, cy=356, radius=232;
constexpr float ca=.935897f, sa=.352274f, tilt=.32f;
constexpr u32 skyAt=0x3000000, bandsAt=0x3500000, lightAt=0x3900000;
constexpr u32 moonAt=0x3d00000, moonLightAt=0x3e00000, ringsAt=0x4000000;
float sq(float t) { return t*t; }
float clamp(float a) { return std::clamp(a,0.f,1.f); }
u32 rgb(float r,float g,float b) {
    auto c=[](float f){return u32(std::clamp(f,0.f,255.f)+.5f);};
    return (c(r)<<16)|(c(g)<<8)|c(b);
}
void backdrop() {
    auto* dst=g_mem+local+skyAt;
    for (u32 y=0;y<h;++y) for (u32 x=0;x<w;++x) {
        float s=x/float(w),t=y/float(h);
        float dust=.6f+.24f*std::sin(12*s+5*t)+.1f*std::sin(37*t+13*s)+.06f*unit();
        float haze=std::exp(-sq((t-.84f+.54f*s+.08f*std::sin(6*s))/.29f))*dust;
        float glow=std::exp(-sq((std::hypot(x-cx,y-cy)-radius)/45));
        float tint=std::exp(-sq((s-.22f)/.4f)-sq((t-.18f)/.51f));
        float n=unit()*3;
        st32(dst+4*(w*y+x),0xff000000|rgb(3+10*haze+19*tint+17*glow+n,
            7+37*haze+8*tint+30*glow+n,17+46*haze+12*tint+40*glow+n));
    }
    for (int i=0;i<2350;++i) {
        int x=6+int(unit()*(w-12)),y=6+int(unit()*(h-12));
        float lum=unit(),scale=lum>.989f ? 1.4f : .25f+.5f*lum;
        u32 tint=unit()<.24f ? 0xffcc92 : 0xc1e9ff;
        for (int j=-5;j<=5;++j) for (int k=-5;k<=5;++k) {
            auto* p=dst+4*((y+j)*int(w)+x+k);
            float a=std::exp(-(j*j+k*k)/sq(scale));
            if (scale>1 && (!j||!k)) a+=.42f*std::exp(-.35f*float(std::abs(j+k)));
            st32(p,0xff000000|mix(ld32(p),tint,a*(.07f+.93f*lum*lum)));
        }
    }
    textures::bind(0xa5,w,h,w*4,1,0x80078000,0x01012000,0,skyAt);
    quad(0,0,w,h,.95f,0); submit(true,false);
}
// Construct diffuse and lighting maps separately in cube space. The second
// map uses the same directions with a different field, sampled on unit 15.
void maps(u32 n,u32 diffuse,u32 light,bool moon) {
    for (u32 face=0;face<6;++face) for (u32 y=0;y<n;++y) for (u32 x=0;x<n;++x) {
        auto [a,b,c]=textures::direction(face,(2*x+1.f)/n-1,(2*y+1.f)/n-1);
        float k=1/std::sqrt(a*a+b*b+c*c); a*=k; b*=k; c*=k;
        float u=a*ca-b*sa,v=a*sa+b*ca;
        float lat=v*std::sqrt(1-tilt*tilt)-c*tilt;
        float q=lat+.021f*std::sin(10*u+lat*7)+.005f*std::sin(24*u+7*std::sin(lat*14))+.002f*std::cos(62*u);
        float cloud=.51f+.20f*std::sin(19*q)+.13f*std::sin(35*q+1)+.07f*std::cos(106*q)+.034f*std::sin(240*q)+.03f*unit();
        float bands=clamp(1.6f*cloud-.33f);
        u32 paint=mix(0x98412d,0xffcd82,bands);
        paint=mix(paint,0xffedd0,clamp((cloud-.54f)*3));
        paint=mix(paint,0x378183,clamp((std::cos(q*11+1)+.1f*std::sin(q*204)-.59f)*2.75f));
        if (moon) {
            float rock=.48f+.15f*std::sin(9*a+4*b)+.19f*std::cos(14*b-2*a)+unit()*.18f;
            paint=mix(0x325164,0xfff1d2,rock);
        }
        float sun=clamp(-.78f*a-.50f*b+.37f*c);
        float rim=std::pow(1-clamp(c),2.4f),lit=std::sqrt(sun);
        float shadow=1;
        if (!moon && lat>0) {
            float along=lat/.817f;
            float dist=std::sqrt(sq(a-.78f*along)+sq(b-.50f*along)+sq(c+.37f*along));
            if (dist>1.24f && dist<2.22f) shadow=(dist>1.79f && dist<1.84f) ? .95f : .65f;
        }
        lit*=shadow;
        u32 lighting=rgb(12+277*lit+45*rim,22+239*lit+88*rim,49+180*lit+176*rim);
        const auto offset=4*(face*n*n+y*n+x);
        st32(g_mem+local+diffuse+offset,0xff000000|paint);
        st32(g_mem+local+light+offset,0xff000000|lighting);
    }
    for (u32 i : {3u,15u}) {
        textures::bind(0xa5,n,n,n*4,1,0x80078000,0x02022000,i,i==3 ? diffuse : light);
        set(0x1a04+32*i,0x1a52d);
    }
}
void sphere(float x,float y,float size,float depth,u32 bank) {
    constexpr u32 sectors=160,rows=54;
    for (u32 j=0;j<=rows;++j) for (u32 i=0;i<=sectors;++i) {
        float phi=tau*i/sectors,theta=.25f*tau*j/rows;
        float a=std::cos(phi)*std::sin(theta),b=std::sin(phi)*std::sin(theta),c=std::cos(theta);
        vertices.push_back({x+size*a,y+size*b,depth-.15f*c,0,a,b,c});
        if (j && i) {
            u32 p=u32(vertices.size())-1, t=p-sectors-1;
            for (u32 ix : {t-1,t,p,p,t-1,p-1}) indices.push_back(u16(ix));
        }
    }
    submit(true,false,true,bank);
}
void rings() {
    constexpr u32 width=1024,height=256;
    for (u32 y=0;y<height;++y) for (u32 x=0;x<width;++x) {
        float t=x/float(width-1),phi=tau*(y+.5f)/height;
        float stripe=.56f+.19f*std::sin(t*146)+.16f*std::sin(t*67)+.13f*std::cos(t*728)+.12f*unit();
        float alpha=(t<.19f ? .39f : t<.58f ? .94f : .72f)*(.57f+.43f*stripe);
        if ((t>.56f && t<.62f) || (t>.82f && t<.84f) || (t>.91f && t<.94f)) alpha*=.09f;
        if (t>.966f || t<.03f) alpha*=.36f;
        float shadow=std::exp(-sq((std::sin(phi)-.1f)*2.8f))*clamp(std::cos(phi)*10);
        u32 paint=mix(0x645067,0xffe7bc,stripe+.06f);
        if (t<.19f || t>.84f) paint=mix(paint,0x76bfd2,.58f);
        paint=mix(paint,0x161934,shadow*.93f);
        st32(g_mem+local+ringsAt+4*(y*width+x),paint|(u32(255*clamp(alpha))<<24));
    }
    // Mip-filter the narrow ring bands as they recede. Every guest level
    // uses the original pitch, including when the shorter dimension hits 1.
    auto* src=g_mem+local+ringsAt;
    u32 rows=height, levels=1;
    for (u32 cols=width/2;cols;cols/=2) {
        auto* dst=src+width*4*rows;
        const u32 nextRows=std::max(1u,rows/2);
        for (u32 y=0;y<nextRows;++y) for (u32 x=0;x<cols;++x) for (u32 ch=0;ch<4;++ch) {
            auto* a=src+(2*y*width+2*x)*4+ch;
            auto* b=rows>1 ? a+width*4 : a;
            dst[4*(y*width+x)+ch]=u8((a[0]+a[4]+b[0]+b[4]+2)/4);
        }
        ++levels; src=dst; rows=nextRows;
    }
    textures::bind(0xa5,width,height,width*4,levels,0x80078000,0x02062000,0,ringsAt);
    for (u32 i=0;i<=384;++i) {
        float f=i/384.f, phi=tau*f;
        for (int edge=0;edge<2;++edge) {
            float r=1.24f+.98f*edge, x=r*std::cos(phi), y=r*std::sin(phi)*tilt;
            vertices.push_back({cx+radius*(x*ca+y*sa),cy+radius*(-x*sa+y*ca),
                .5f-.15f*std::sqrt(1-tilt*tilt)*r*std::sin(phi),0,float(edge),f,0});
        }
        if (i) for (u32 k : {0,1,2,2,1,3}) indices.push_back(u16(2*i-2+k));
    }
    set(0x310,1); set(0x314,0x00010302); set(0x318,0x0303); set(0x320,0x80068006);
    submit(true,true,true,3);
}
void render() {
    w=1280; h=720; init(); seed=713;
    program(true); backdrop();
    textures::multiply((1u<<3)|(1u<<15));
    maps(128,moonAt,moonLightAt,true); sphere(1028,526,48,.72f,1);
    maps(384,bandsAt,lightAt,false); sphere(cx,cy,radius,.5f,2);
    program(true); rings();
}
}

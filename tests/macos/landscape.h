// Afterglow — an original two-pass RSX scene. The texture is just the sky
// and water gradient. Terrain, reflections, stars and the beacon are geometry.
#pragma once
namespace {
u32 seed = 42;
float unit() { seed = seed*1664525u + 1013904223u; return float(seed>>8) / 16777216.f; }
u32 mix(u32 a,u32 b,float t) {
    t=std::clamp(t,0.f,1.f);
    u32 rgb=0;
    for (u32 s : {0,8,16}) rgb |= u32(std::lerp(float(a>>s&255),float(b>>s&255),t)+.5f)<<s;
    return rgb;
}
void sky() {
    constexpr u32 start=0x1800000, tw=640, th=360;
    for (u32 y=0;y<th;y++) for (u32 x=0;x<tw;x++) {
        float a=2*x,b=2*y;
        const float radius=std::hypot(a-463,b-271);
        u32 c=b<212 ? mix(0x101531,0xa24b70,b/212) : mix(0xa24b70,0xffac72,(b-212)/196);
        c=mix(c,0xff7546,.8f*std::exp(-radius*radius/87000.f));
        c=mix(c,0xffda83,.9f*std::exp(-radius*radius/19050.f));
        if (b>=420) {
            c=mix(0xea8567,0x173957,std::pow((b-420)/300,.45f));
            c=mix(c,0xff9a65,std::exp(-std::pow((a-463)/(95.f+(b-420)*.8f),2.f))*(.9f-(b-420)/370));
        }
        c=mix(c,unit()<.5f ? 0xffffff : 0,unit()*.018f);
        st32(g_mem+local+start+(y*tw+x)*4,0xff000000|c);
    }
    set(0x1a00,start); set(0x1a04,0x1a529); set(0x1a08,0x30303);
    set(0x1a0c,0x80078000); set(0x1a10,0xaae4); set(0x1a14,0x02022000);
    set(0x1a18,tw<<16|th); set(0x1a1c,0); set(0x1840,(1u<<20)|tw*4);
    quad(0,0,w,h,.99f,0);
}
float z;
void triangle(float ax,float ay,float bx,float by,float cx,float cy,u32 a,u32 b,u32 c) {
    u32 n=vertices.size();
    vertices.insert(vertices.end(),{{ax,ay,z,a},{bx,by,z,b},{cx,cy,z,c}});
    indices.insert(indices.end(),{u16(n),u16(n+1),u16(n+2)});
}
void tri(float x,float y,float a,float b,float c,float d,u32 col) { triangle(x,y,a,b,c,d,col,col,col); }
void box(float l,float top,float r,float bot,u32 col) { quad(l,top,r,bot,z,col); }
void line(float x,float y,float a,float b,float thickness,u32 c) {
    const float k=thickness*.5f/std::hypot(a-x,b-y), dx=(b-y)*k,dy=(x-a)*k;
    tri(x-dx,y-dy,x+dx,y+dy,a+dx,b+dy,c); tri(x-dx,y-dy,a+dx,b+dy,a-dx,b-dy,c);
}
void pine(float x,float y,float size,u32 c) {
    box(x-.014f*size,y-size*.92f,x+.014f*size,y,c);
    for (int i=0;i<8;++i) {
        float a=y-size*(1-i*.094f),b=a+size*(.25f+unit()*.04f),r=size*(.045f+i*.014f);
        tri(x,a,x-r,b,x+r,b-size*.02f,c);
        tri(x,a+size*.1f,x-r*1.25f,b+size*.018f,x+r*.5f,b-size*.05f,c);
    }
}
void ridge(std::initializer_list<std::pair<float,float>> points,float bottom,u32 light,u32 shade,u32 base) {
    auto [px,py]=*points.begin();
    for (auto [x,y] : points) {
        if (x==px) continue;
        auto c=mix(y<py ? light:shade,base,unit()*.42f);
        float a=px+(x-px)*(.3f+.4f*unit());
        triangle(px,py,x,y,a,bottom,c,c,base);
        triangle(px,py,px,bottom,a,bottom,shade,base,base);
        triangle(x,y,a,bottom,x,bottom,light,base,base);
        px=x; py=y;
    }
}
void lookout(bool beacon) {
    constexpr u32 dark=0x11162d, side=0x30213a, hot=0xffbc63;
    z=.235f;
    for (int n=0;n<3;n++) {
        int x=911+n*29;
        line(x,280,x+(n-1)*24,490,9,dark);
    }
    for (int n=0;n<3;n++) {
        float y=296+n*55, r=32+n*7;
        line(940-r,y,940+r,y,4,side);
        line(940-r,y,940+r+8,y+55,4,dark); line(940+r,y,940-r-8,y+55,4,dark);
    }
    z=.23f;
    box(888,280,993,294,dark); box(901,234,978,285,side);
    box(876,266,1004,273,dark); box(868,231,1008,238,dark);
    tri(865,232,944,206,1012,232,dark);
    box(930,204,948,223,dark); line(929,207,926,138,3,dark);
    line(926,157,879,231,1,dark); line(926,151,974,227,1,dark);
    line(950,182,951,221,3,dark); line(943,191,963,191,2,dark);
    line(920,174,935,174,2,dark);
    z=.22f;box(924,136,929,140,beacon ? 0xff764c : 0x171a36);
    box(885,238,993,266,dark); box(901,273,951,280,0x96434a);
    z=.21f;
    for (int i=0;i<6;i++) {
        float x=890+i*17;
        box(x,240,x+14,262,i<3 ? hot : i==3 ? 0xf07d47:0xa5484b);
    }
    box(869,229,990,230,0xff8951); box(867,264,1008,266,0xd2544b);
    for (int i=0;i<3;++i) {
        float x=880+i*116;
        if (i<2) { box(x,253,x+2,279,dark); box(x-9,256,x+10,258,dark); }
    }
    for (int k=0;k<2;++k) for (int i=0;i<30;++i) {
        auto cable=[&](float t) { return 266+85*t+65*std::sin(t*3.141593f)+k*5; };
        line(996+i*10,cable(i/30.f),1006+i*10,cable((i+1)/30.f),1.4f,dark);
    }
}
void landscape(bool beacon=true) {
    w=1280; h=720;
    seed=42; vertices.clear(); indices.clear();
    if (!ctl) init();
    else { set(0x1d90,0xff0b1933); set(0x1d94,0xf3); }
    program(true); sky(); submit(true,false); program();
    z=.94f;
    for(int i=0;i<155;++i) {
        float x=unit()*w, y=unit()*192, r=.32f+unit()*.73f;
        box(x-r,y-r,x+r,y+r,mix(0xfdebe3,0x963d63,y/230));
    }
    for (int i=0;i<128;i++) {
        float a=i*.049087385f,b=(i+1)*.049087385f;
        auto sun=[](float t) {return mix(0xfff8c4,0xffbe5e,(1+std::sin(t))*.5f);};
        triangle(463,271,463+101*std::cos(a),271+101*std::sin(a),463+101*std::cos(b),271+101*std::sin(b),0xffed99,sun(a),sun(b));
    }
    z=.92f;
    for (int i=0;i<36;i++) {
        float x=unit()*w,y=166+unit()*162,r=20+unit()*151;
        tri(x,y,x+r,y-2,x+r*.66f,y+unit()*5,mix(0xff9472,0xb84068,unit()*.5f));
    }
    z=.84f;
    ridge({{0,250},{94,270},{153,221},{192,270},{240,246},{317,315},{356,293},{385,322},{427,301},{455,329},{504,311},{542,326},{660,217},{693,244},{770,194},{873,297},{940,311},{1184,176},{1280,230}},421,0xf79370,0xaa4865,0xffb170);
    z=.72f;
    ridge({{0,244},{66,202},{120,275},{143,266},{186,307},{222,270},{241,292},{266,281},{349,352},{392,346},{447,379},{501,361},{545,375},{659,302},{701,322},{797,245},{831,255},{876,314},{950,283},{1040,293},{1160,175},{1280,213}},422,0xb95262,0x69335b,0xdf7465);
    z=.64f;
    ridge({{0,144},{44,178},{87,242},{131,226},{206,320},{234,312},{317,376},{373,390},{408,413},{525,422},{605,404},{649,367},{712,352},{744,318},{840,377},{994,376},{1056,317},{1090,324},{1181,247},{1280,185}},425,0x73365a,0x37274f,0x9d4b66);
    z=.61f;
    for (int i=0;i<650;++i) {
        float x=unit()*w,y=425+unit()*255;
        box(x,y,x+unit()*73,y+unit()*2,mix(0x462348,0xfc9773,unit()*.66f));
    }
    z=.59f;
    for (int i=0;i<90;++i) {
        float y=425+unit()*200, x=463+(unit()-.5f)*(90+(y-425)*1.4f),r=unit()*(40-(y-425)*.12f);
        box(x-r,y,x+r,y+unit()*3,mix(0xffdb88,0xf56253,(y-425)/200));
    }
    z=.51f;
    ridge({{0,313},{79,348},{136,344},{274,406},{310,410},{375,438},{418,440}},446,0x3b2852,0x241f43,0x542c56);
    ridge({{614,449},{700,427},{749,420},{853,383},{1001,379},{1120,316},{1280,308}},454,0x592953,0x251e45,0x50305b);
    z=.46f;
    for (int i=0;i<145;i++) {
        float x=unit()*320; pine(x,430-(320-x)*.27f,12+unit()*45,0x2c2042);
        x=780+unit()*500; pine(x,444-(x-780)*.28f,18+unit()*65,0x291e42);
    }
    z=.36f;
    ridge({{0,345},{140,419},{220,433},{308,478},{358,483}},487,0x15233d,0x1a1c3c,0x252346);
    ridge({{568,530},{690,496},{732,475},{850,433},{952,428},{1027,412},{1190,370},{1280,362}},535,0x1c2140,0x111833,0x131c38);
    lookout(beacon);
    z=.20f;
    for (int i=0;i<70;++i) {
        float x=748+unit()*530; pine(x,500-(x-748)*.17f,25+unit()*75,0x12162d);
    }
    z=.16f;
    ridge({{0,475},{100,516},{158,527},{266,567},{315,578},{356,608},{480,657},{638,673},{829,644},{929,590},{1123,512},{1280,447}},720,0x10162b,0x0a1226,0x070f20);
    z=.13f;
    for (int i=0;i<55;i++) {
        float x=unit()*390; pine(x,515+.35f*x,40+unit()*(222-x*.45f),0x0b1326);
        x=940+unit()*340; pine(x,620-.34f*(x-940),60+unit()*(100+(x-940)*.45f),0x0b1326);
    }
    z=.09f; pine(65,570,427,0x080f21); pine(158,585,298,0x080f21); pine(1240,560,450,0x090f22);
    for (int i=0;i<5;++i) {
        float x=530+unit()*160,y=163+unit()*83,r=4+unit()*8;
        tri(x-r,y-3,x,y,x+2,y+3,0x40223b); tri(x,y+3,x+r,y-5,x+2,y,0x40223b);
    }
    submit();
}
}

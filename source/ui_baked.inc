typedef struct { uint16_t x,y,w,h,px,py,pw,ph; } UiRegion;
typedef struct {
    C3D_Tex tex;
    UiRegion *regions;
    unsigned count, last, width, height;
    char name[80];
} UiAtlas;
static UiAtlas ui_atlases[257];

static void release_ui(unsigned id)
{
    UiAtlas *atlas = &ui_atlases[id];
    if (atlas->tex.data) C3D_TexDelete(&atlas->tex);
    free(atlas->regions);
    memset(atlas, 0, sizeof *atlas);
}

static bool load_ui(unsigned id, const char *name, unsigned w, unsigned h)
{
    char path[180];
    snprintf(path, sizeof path, "sdmc:/3ds/Asphalt4/ui-baked/%s.ui", name);
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    uint32_t hdr[6];
    UiAtlas *a = &ui_atlases[id];
    char original_path[180];
    snprintf(original_path,sizeof original_path,"sdmc:/3ds/Asphalt4/ui-baked/%s.orig",name);
    struct stat info;
    if (stat(original_path,&info)!=0 || info.st_size!=(off_t)((w<8?8:w)*(h<8?8:h)*4)) {
        fclose(file);
        return false;
    }
    bool ok = fread(hdr,sizeof hdr,1,file)==1 && !memcmp(hdr,"UI20",4) &&
        hdr[1]==(w<8?8:w) && hdr[2]==(h<8?8:h) && hdr[5]>0 && hdr[5]<=4096;
    if (ok) {
        for (unsigned i=3;i<=4;++i)
            ok &= hdr[i]>=8 && hdr[i]<=1024 && !(hdr[i] & (hdr[i]-1));
    }
    if (ok) {
        a->regions = malloc(hdr[5]*sizeof(UiRegion));
        ok = a->regions && fread(a->regions,sizeof(UiRegion),hdr[5],file)==hdr[5];
    }
    for (unsigned i=0;ok && i<hdr[5];++i) {
        UiRegion r=a->regions[i];
        ok = r.w && r.h && r.pw && r.ph && r.x+r.w<=w && r.y+r.h<=h &&
             r.px+r.pw<=hdr[3] && r.py+r.ph<=hdr[4];
    }
    if (ok) ok = C3D_TexInit(&a->tex,hdr[3],hdr[4],GPU_RGBA8);
    if (ok) ok = fread(a->tex.data,1,a->tex.size,file)==a->tex.size && fgetc(file)==EOF;
    fclose(file);
    if (!ok) {
        release_ui(id);
        probe_log("UI fallback %s\n",name);
        return false;
    }
    a->width=w; a->height=h; a->count=hdr[5];
    strcpy(a->name,name);
    textures[id]=a->tex;
    memset(&a->tex,0,sizeof a->tex);
    C3D_TexFlush(&textures[id]);
    C3D_TexSetFilter(&textures[id],GPU_NEAREST,GPU_NEAREST);
    C3D_TexSetWrap(&textures[id],GPU_CLAMP_TO_EDGE,GPU_CLAMP_TO_EDGE);
    probe_log("UI baked %s %lu regions\n",name,(unsigned long)a->count);
    return true;
}

static int ui_region(UiAtlas *a, const Vertex *v, unsigned count)
{
    float lx=INFINITY,ly=INFINITY,hx=-INFINITY,hy=-INFINITY;
    for (unsigned i=0;i<count;++i) {
        float x=v[i].u*a->width, y=(1-v[i].v)*a->height;
        if (x<lx) lx=x;
        if (x>hx) hx=x;
        if (y<ly) ly=y;
        if (y>hy) hy=y;
    }
    for (unsigned i=0;i<a->count;++i) {
        unsigned k=a->last+i;
        if(k>=a->count) k-=a->count;
        UiRegion r=a->regions[k];
        if (lx>=r.x-0.01f && ly>=r.y-0.01f && hx<=r.x+r.w+0.01f && hy<=r.y+r.h+0.01f) {
            a->last=k;
            return (int)k;
        }
    }
    return -1;
}

/* A draw can span multiple original sprite rectangles. Such draws need
   the logical sheet. Most sheets only ever use their reduced atlas. */
static C3D_Tex *logical_ui(unsigned id)
{
    UiAtlas *a=&ui_atlases[id];
    if (!a->count) return &textures[id];
    if (!a->tex.data) {
        char path[180];
        snprintf(path,sizeof path,"sdmc:/3ds/Asphalt4/ui-baked/%s.orig",a->name);
        FILE *f=fopen(path,"rb");
        unsigned w=a->width<8?8:a->width, h=a->height<8?8:a->height;
        if (!f || !C3D_TexInit(&a->tex,w,h,GPU_RGBA8))
            probe_stop("UI logical page unavailable");
        bool ok=fread(a->tex.data,1,a->tex.size,f)==a->tex.size;
        fclose(f);
        if (!ok) probe_stop("UI logical page incomplete");
        C3D_TexFlush(&a->tex);
        probe_log("UI logical page %s\n",a->name);
    }
    a->tex.param=textures[id].param;
    return &a->tex;
}
static C3D_Tex *map_ui(unsigned id, Vertex *vertices, unsigned count, unsigned mode, C3D_Tex *original)
{
    UiAtlas *a=&ui_atlases[id];
    if (!a->count || !original) return original;
    if (mode!=4 && mode!=5) return logical_ui(id);
    unsigned step=mode==4?3:count;
    /* Validate the whole batch before changing any coordinates. */
    static uint16_t matches[MAX_VERTICES/3+1];
    for (unsigned i=0;i<count;i+=step) {
        int match=ui_region(a,vertices+i,step);
        if (match<0) return logical_ui(id);
        matches[i/step]=(uint16_t)match;
    }
    for (unsigned i=0;i<count;i+=step) {
        UiRegion r=a->regions[matches[i/step]];
        float sx=(float)r.pw/r.w, sy=(float)r.ph/r.h;
        for (unsigned j=i;j<i+step;++j) {
            Vertex *v=&vertices[j];
            v->u=(r.px+(v->u*a->width-r.x)*sx)/original->width;
            v->v=1-(r.py+((1-v->v)*a->height-r.y)*sy)/original->height;
        }
    }
    return original;
}

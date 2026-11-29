// nanovg_sw_glyphcache.h - optional glyph coverage cache for nanovg_sw atlas text
// Usage: #define NVGSW_GLYPH_CACHE before including nanovg_sw.h w/ NANOVG_SW_IMPLEMENTATION; nanovg_sw.h then includes
//  this file (in its implementation section - it uses nanovg_sw's internal types and functions)
// W/o the cache, nanovg_sw computes the coverage mask of every glyph quad for every frame (swnvg__glyphCoverage); w/
//  it, masks are computed once per glyph, size, and subpixel offset and reused: atlas text pages are ~4x faster
//  (summed atlas; more for SDF), at the cost of a few hundred KB of memory and rounding glyph positions to
//  1/SWNVG_GLYPH_SUBPX px.
// - masks are grouped by size into "strikes" (as in Skia), each w/ its own arena and hash table; least recently used
//  strikes not used in the current frame are freed when the cache exceeds SWNVG_GLYPH_CACHE_BYTES (soft limit)
// - masks are built at flush, single threaded, before rasterization (swnvg__glyphCacheBuild): nanovg uploads new
//  glyphs to the atlas after submitting the text that uses them; rasterization threads only read masks
// - quads w/o a cached mask (e.g. allocation failure) are drawn w/o the cache

#ifndef NANOVG_SW_GLYPHCACHE_H
#define NANOVG_SW_GLYPHCACHE_H

#ifndef NANOVG_SW_IMPLEMENTATION
#error "nanovg_sw_glyphcache.h is included by nanovg_sw.h - #define NVGSW_GLYPH_CACHE instead of including it"
#endif

#ifndef SWNVG_GLYPH_CACHE_BYTES
#define SWNVG_GLYPH_CACHE_BYTES (4 << 20)
#endif
// subpixel positions per pixel, in x and y, for cached glyph masks (glyph position is rounded to 1/SWNVG_GLYPH_SUBPX)
#ifndef SWNVG_GLYPH_SUBPX
#define SWNVG_GLYPH_SUBPX 4
#endif
#define SWNVG__GLYPH_BLOCK_SIZE 16384

typedef struct SWNVGglyphMask {
  float s00, t00;  // key: atlas texel coords of glyph quad origin
  int fx, fy;  // key: quantized subpixel offset of quad origin
  SWNVGquadMask m;  // position (x, y) not used; data NULL for empty hash table slot
} SWNVGglyphMask;

typedef struct SWNVGglyphBlock {
  struct SWNVGglyphBlock* next;
  int size, used;
} SWNVGglyphBlock;  // followed by mask data

typedef struct SWNVGstrike {
  int image;  // atlas image; 0 if atlas has changed (strike is freed once not used in current frame)
  float ds, dt, radius;
  int frame;  // last frame in which strike was used
  SWNVGglyphMask* masks;  // open addressing hash table
  int nmasks, cmasks;
  SWNVGglyphBlock* blocks;
  size_t bytes;
} SWNVGstrike;

typedef struct SWNVGglyphCache {
  SWNVGstrike* strikes;
  int nstrikes, cstrikes;
  size_t bytes;
  int frame;
  SWNVGquadMask* quadMasks;  // per atlas quad (2 verts) in gl->verts; data NULL if not cached
  int nquadMasks, cquadMasks;  // nquadMasks: number of valid entries for current flush
  float* corners;  // summed text: summed-area values at pixel corners for previous and current row
  int ccorners;
} SWNVGglyphCache;

static void swnvg__freeStrike(SWNVGglyphCache* gc, int idx)
{
  SWNVGstrike* st = &gc->strikes[idx];
  SWNVGglyphBlock* b = st->blocks;
  while(b) {
    SWNVGglyphBlock* next = b->next;
    free(b);
    b = next;
  }
  free(st->masks);
  gc->bytes -= st->bytes;
  gc->strikes[idx] = gc->strikes[--gc->nstrikes];
}

// free dead strikes and least recently used strikes until cache is within budget; strikes used in current frame are
//  never freed (this frame's quads reference their masks), so budget can be exceeded until next flush
static void swnvg__evictStrikes(SWNVGglyphCache* gc)
{
  int i;
  for(i = gc->nstrikes - 1; i >= 0; --i) {
    if(gc->strikes[i].image == 0 && gc->strikes[i].frame != gc->frame)
      swnvg__freeStrike(gc, i);
  }
  while(gc->bytes > SWNVG_GLYPH_CACHE_BYTES) {
    int lru = -1;
    for(i = 0; i < gc->nstrikes; ++i) {
      SWNVGstrike* st = &gc->strikes[i];
      if(st->frame != gc->frame && (lru < 0 || st->frame < gc->strikes[lru].frame))
        lru = i;
    }
    if(lru < 0) return;
    swnvg__freeStrike(gc, lru);
  }
}

static SWNVGstrike* swnvg__getStrike(SWNVGglyphCache* gc, int image, float ds, float dt, float radius)
{
  int i;
  SWNVGstrike* st;
  for(i = 0; i < gc->nstrikes; ++i) {
    st = &gc->strikes[i];
    if(st->image == image && st->ds == ds && st->dt == dt && st->radius == radius) {
      st->frame = gc->frame;
      return st;
    }
  }
  if(gc->nstrikes + 1 > gc->cstrikes) {
    int cstrikes = swnvg__maxi(gc->nstrikes + 1, 8) + gc->cstrikes/2;
    SWNVGstrike* strikes = (SWNVGstrike*)realloc(gc->strikes, sizeof(SWNVGstrike)*cstrikes);
    if(!strikes) return NULL;
    gc->strikes = strikes;
    gc->cstrikes = cstrikes;
  }
  st = &gc->strikes[gc->nstrikes++];
  memset(st, 0, sizeof(SWNVGstrike));
  st->image = image;  st->ds = ds;  st->dt = dt;  st->radius = radius;
  st->frame = gc->frame;
  return st;
}

static unsigned int swnvg__hashGlyph(float s00, float t00, int fx, int fy)
{
  unsigned int a, b, h;
  memcpy(&a, &s00, sizeof(a));
  memcpy(&b, &t00, sizeof(b));
  h = a*0x9E3779B1u ^ b*0x85EBCA77u ^ (unsigned int)(fx*SWNVG_GLYPH_SUBPX + fy)*0xC2B2AE3Du;
  return h ^ (h >> 15);
}

// returns matching or empty slot
static SWNVGglyphMask* swnvg__findGlyph(SWNVGstrike* st, float s00, float t00, int fx, int fy)
{
  unsigned int mask = st->cmasks - 1, i = swnvg__hashGlyph(s00, t00, fx, fy) & mask;
  SWNVGglyphMask* m = &st->masks[i];
  while(m->m.data && !(m->s00 == s00 && m->t00 == t00 && m->fx == fx && m->fy == fy)) {
    i = (i + 1) & mask;
    m = &st->masks[i];
  }
  return m;
}

static int swnvg__growStrike(SWNVGglyphCache* gc, SWNVGstrike* st)
{
  int i, ncmasks = st->cmasks ? 2*st->cmasks : 64;
  SWNVGstrike old = *st;
  st->masks = (SWNVGglyphMask*)calloc(ncmasks, sizeof(SWNVGglyphMask));
  if(!st->masks) { st->masks = old.masks; return 0; }
  st->cmasks = ncmasks;
  for(i = 0; i < old.cmasks; ++i) {
    SWNVGglyphMask* m = &old.masks[i];
    if(m->m.data)
      *swnvg__findGlyph(st, m->s00, m->t00, m->fx, m->fy) = *m;
  }
  free(old.masks);
  size_t delta = (ncmasks - old.cmasks)*sizeof(SWNVGglyphMask);
  st->bytes += delta;
  gc->bytes += delta;
  return 1;
}

static unsigned char* swnvg__strikeAlloc(SWNVGglyphCache* gc, SWNVGstrike* st, int n)
{
  SWNVGglyphBlock* b = st->blocks;
  unsigned char* p;
  if(!b || b->used + n > b->size) {
    int size = swnvg__maxi(n, SWNVG__GLYPH_BLOCK_SIZE);
    b = (SWNVGglyphBlock*)malloc(sizeof(SWNVGglyphBlock) + size);
    if(!b) return NULL;
    b->size = size;
    b->used = 0;
    b->next = st->blocks;
    st->blocks = b;
    st->bytes += size;
    gc->bytes += size;
  }
  p = (unsigned char*)(b + 1) + b->used;
  b->used += n;
  return p;
}

// find or create cached coverage mask for atlas quad (v00, v11); qm->data = NULL if quad can't be cached
static void swnvg__getGlyphMask(SWNVGglyphCache* gc, SWNVGcall* call, SWNVGstrike* st, NVGvertex* v00,
    NVGvertex* v11, SWNVGquadMask* qm, int sdf)
{
  SWNVGtexture* tex = call->tex;
  // quad origin, w/ fractional part rounded to 1/SWNVG_GLYPH_SUBPX
  float fx0 = floorf(v00->x0), fy0 = floorf(v00->y0);
  int qx = (int)((v00->x0 - fx0)*SWNVG_GLYPH_SUBPX + 0.5f), qy = (int)((v00->y0 - fy0)*SWNVG_GLYPH_SUBPX + 0.5f);
  int ix = (int)fx0, iy = (int)fy0;
  if(qx == SWNVG_GLYPH_SUBPX) { qx = 0; ++ix; }
  if(qy == SWNVG_GLYPH_SUBPX) { qy = 0; ++iy; }
  float fracx = (float)qx/SWNVG_GLYPH_SUBPX, fracy = (float)qy/SWNVG_GLYPH_SUBPX;
  float s00 = tex->width * v00->x1, t00 = tex->height * v00->y1;
  SWNVGglyphMask* m;
  int w, h;
  qm->data = NULL;
  // check before lookup: mirrored quads would match the unmirrored glyph's mask; quad size varies slightly between
  //  instances of a glyph due to rounding, so round mask size up generously (+0.01) - it must fit all instances
  if(!swnvg__glyphMaskSize(call, v00, v11, fracx + 0.01f, fracy + 0.01f, &w, &h)) return;
  if(2*(st->nmasks + 1) > st->cmasks && !swnvg__growStrike(gc, st)) return;
  m = swnvg__findGlyph(st, s00, t00, qx, qy);
  if(!m->m.data) {
    int y;
    unsigned char* buf;
    if(!sdf && !swnvg__growBuf((void**)&gc->corners, &gc->ccorners, 2*(w + 1)*sizeof(float))) return;
    // spans (2 x uint16 per row), then mask; size kept even so spans stay aligned
    buf = swnvg__strikeAlloc(gc, st, 4*h + ((w*h + 1) & ~1));
    if(!buf) return;
    m->m.spans = (unsigned short*)buf;
    m->m.data = buf + 4*h;
    m->m.w = w;  m->m.h = h;
    swnvg__glyphCoverage(call, v00, v11, fracx, fracy, w, h, gc->corners, m->m.data, sdf);
    // first and last non-zero pixel of each row, so blending can skip empty pixels (~45% of mask) quickly
    for(y = 0; y < h; ++y) {
      const unsigned char* row = m->m.data + y*w;
      int first = 0, last = w - 1;
      while(first < w && !row[first]) ++first;
      while(last > first && !row[last]) --last;
      m->m.spans[2*y] = first;
      m->m.spans[2*y+1] = last;  // first == w, last == w - 1 for empty row
    }
    m->s00 = s00;  m->t00 = t00;  m->fx = qx;  m->fy = qy;
    ++st->nmasks;
  }
  *qm = m->m;
  qm->x = ix;  qm->y = iy;
}

// hooks called by nanovg_sw

// find or create coverage masks for all atlas text quads; called at flush, single threaded, before rasterization
static void swnvg__glyphCacheBuild(SWNVGcontext* gl)
{
  int i, j, sdf = (gl->flags & NVG_SDF_TEXT) ? 1 : 0;
  SWNVGglyphCache* gc = gl->glyphCache;
  if(!gc) {
    gc = gl->glyphCache = (SWNVGglyphCache*)calloc(1, sizeof(SWNVGglyphCache));
    if(!gc) return;
  }
  gc->nquadMasks = 0;  // glyphs drawn w/o cache if anything below fails
  ++gc->frame;  // previous flush is done, so masks referenced by its quads are no longer needed
  swnvg__evictStrikes(gc);  // before getStrike, since freeing strikes moves them
  if(!swnvg__growBuf((void**)&gc->quadMasks, &gc->cquadMasks, (gl->nverts/2)*sizeof(SWNVGquadMask))) return;
  for(i = 0; i < gl->ncalls; i++) {
    SWNVGcall* call = &gl->calls[i];
    if(call->type != SWNVG_PAINT_ATLAS) continue;
    int nquads = call->triangleCount/2;
    NVGvertex* verts = &gl->verts[call->triangleOffset];
    SWNVGquadMask* qm = &gc->quadMasks[call->triangleOffset/2];
    SWNVGstrike* st = call->tex ?
        swnvg__getStrike(gc, call->image, call->paintMat[0], call->paintMat[3], call->radius) : NULL;
    for(j = 0; j < nquads; ++j) {
      if(st)
        swnvg__getGlyphMask(gc, call, st, &verts[2*j], &verts[2*j+1], &qm[j], sdf);
      else
        qm[j].data = NULL;
    }
  }
  gc->nquadMasks = gl->nverts/2;
}

// cached mask for quad idx (index in gl->verts / 2), or NULL; called by rasterization threads
static const SWNVGquadMask* swnvg__glyphCacheMask(SWNVGcontext* gl, int idx)
{
  SWNVGglyphCache* gc = gl->glyphCache;
  return gc && idx < gc->nquadMasks && gc->quadMasks[idx].data ? &gc->quadMasks[idx] : NULL;
}

// atlas image has changed or been deleted: cached masks are no longer valid
static void swnvg__glyphCacheTextureChanged(SWNVGcontext* gl, int image)
{
  int i;
  SWNVGglyphCache* gc = gl->glyphCache;
  if(!gc) return;
  for(i = 0; i < gc->nstrikes; ++i) {
    if(gc->strikes[i].image == image)
      gc->strikes[i].image = 0;
  }
}

static void swnvg__glyphCacheDelete(SWNVGcontext* gl)
{
  SWNVGglyphCache* gc = gl->glyphCache;
  if(!gc) return;
  while(gc->nstrikes > 0)
    swnvg__freeStrike(gc, gc->nstrikes - 1);
  free(gc->strikes);
  free(gc->quadMasks);
  free(gc->corners);
  free(gc);
  gl->glyphCache = NULL;
}

#endif // NANOVG_SW_GLYPHCACHE_H

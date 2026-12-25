/* Bounded subdivision, adapted from stb_truetype (vendor license). */
static void font_work(void)
{
    if (!font_spend(&font_stb_current->budget->visits, 1)) font_stb_fail(FONT_LIMIT);
}

static void font_add_point(stbtt__point *points, int n, float x, float y)
{
    if ((size_t)n >= font_stb_current->budget->edges || n >= INT_MAX - 1) font_stb_fail(FONT_LIMIT);
    if ((size_t)n >= font_stb_current->point_capacity) font_stb_fail(FONT_CAPACITY);
    if (points) points[n] = (stbtt__point){x, y};
}

// tessellate until threshold p is happy... @TODO warped to compensate for non-linear stretching
static void font_curve(stbtt__point *points, int *num_points, float x0, float y0, float x1, float y1, float x2, float y2, float objspace_flatness_squared, int n)
{
   font_work();
   // midpoint
   float mx = (x0 + 2*x1 + x2)/4;
   float my = (y0 + 2*y1 + y2)/4;
   // versus directly drawn line
   float dx = (x0+x2)/2 - mx;
   float dy = (y0+y2)/2 - my;
   if (n > 16) /* Donor subdivision depth. */
      font_stb_fail(FONT_LIMIT);
   if (dx*dx+dy*dy > objspace_flatness_squared) { // half-pixel error allowed... need to be smaller if AA
      font_curve(points, num_points, x0,y0, (x0+x1)/2.0f,(y0+y1)/2.0f, mx,my, objspace_flatness_squared,n+1);
      font_curve(points, num_points, mx,my, (x1+x2)/2.0f,(y1+y2)/2.0f, x2,y2, objspace_flatness_squared,n+1);
   } else {
      font_add_point(points, *num_points,x2,y2);
      *num_points = *num_points+1;
   }
}

static void font_cubic(stbtt__point *points, int *num_points, float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, float objspace_flatness_squared, int n)
{
   font_work();
   // @TODO this "flatness" calculation is just made-up nonsense that seems to work well enough
   float dx0 = x1-x0;
   float dy0 = y1-y0;
   float dx1 = x2-x1;
   float dy1 = y2-y1;
   float dx2 = x3-x2;
   float dy2 = y3-y2;
   float dx = x3-x0;
   float dy = y3-y0;
   float longlen = (float) (STBTT_sqrt(dx0*dx0+dy0*dy0)+STBTT_sqrt(dx1*dx1+dy1*dy1)+STBTT_sqrt(dx2*dx2+dy2*dy2));
   float shortlen = (float) STBTT_sqrt(dx*dx+dy*dy);
   float flatness_squared = longlen*longlen-shortlen*shortlen;

   if (n > 16) /* Donor subdivision depth. */
      font_stb_fail(FONT_LIMIT);

   if (flatness_squared > objspace_flatness_squared) {
      float x01 = (x0+x1)/2;
      float y01 = (y0+y1)/2;
      float x12 = (x1+x2)/2;
      float y12 = (y1+y2)/2;
      float x23 = (x2+x3)/2;
      float y23 = (y2+y3)/2;

      float xa = (x01+x12)/2;
      float ya = (y01+y12)/2;
      float xb = (x12+x23)/2;
      float yb = (y12+y23)/2;

      float mx = (xa+xb)/2;
      float my = (ya+yb)/2;

      font_cubic(points, num_points, x0,y0, x01,y01, xa,ya, mx,my, objspace_flatness_squared,n+1);
      font_cubic(points, num_points, mx,my, xb,yb, x23,y23, x3,y3, objspace_flatness_squared,n+1);
   } else {
      font_add_point(points, *num_points,x3,y3);
      *num_points = *num_points+1;
   }
}

static int font_flatten_pass(const stbtt_vertex *vertices, int count,
                             float flatness, stbtt__point *points, int *lengths)
{
    float x = 0, y = 0;
    int n = 0, contour = -1, start = 0;
    for (int i = 0; i < count; ++i) {
        font_work();
        const stbtt_vertex *v = &vertices[i];
        if (v->type == STBTT_vmove) {
            if (contour >= 0) lengths[contour] = n - start;
            ++contour;
            start = n;
        }
        if (contour < 0) font_stb_assert_fail();
        switch (v->type) {
        case STBTT_vmove:
        case STBTT_vline:
            font_add_point(points, n++, v->x, v->y);
            break;
        case STBTT_vcurve:
            font_curve(points, &n, x, y, v->cx, v->cy, v->x, v->y, flatness, 0);
            break;
        case STBTT_vcubic:
            font_cubic(points, &n, x, y, v->cx, v->cy, v->cx1, v->cy1,
                       v->x, v->y, flatness, 0);
            break;
        }
        x = v->x;
        y = v->y;
    }
    if (contour >= 0) lengths[contour] = n - start;
    return n;
}

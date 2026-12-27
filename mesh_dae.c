/*
 *  COLLADA, versions 1.4 and 1.5 - see mesh_reader.h. C library only.
 *
 *  The scene of the file, its instances and transforms, with the colours of the
 *  materials and of the vertices. The pictures of the materials are other files,
 *  which are not asked for. A model with bones is drawn as it was bound to them;
 *  animations, curves, lines, lights and cameras are left out.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_reader.h"

#define NONE 0xFFFFFFFFu
#define MAX_DEPTH 160
/* corners drawn, all instances together, and nodes visited */
#define MAX_CORNERS 30000000
#define MAX_VISITS 1000000

typedef struct
{
	const char *s;
	size_t n;
} Str;

typedef struct
{
	Str name, attrs, text;    /* text: up to the first child */
	unsigned int parent, child, last, next;
} Node;

typedef struct
{
	float *v;                 /* NULL until it has been read */
	size_t n, cap;
	unsigned int node;        /* the <source> */
	size_t offset, stride, count;
} Source;

typedef struct
{
	unsigned int node;        /* the <material> */
	unsigned int mat;
} Made;

typedef struct
{
	Mesh *mesh;
	Node *node;       size_t nn, cn;
	unsigned int *id; size_t nid;    /* the nodes that have one, by hash; a power of two */
	Source *src;      size_t ns, cs;
	Made *made;       size_t nm, cm;
	size_t corners, visits;
} Dae;

/* ---- XML ---- */

static int space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static int eq(Str s, const char *w) { return s.n == strlen(w) && !memcmp(s.s, w, s.n); }

static Str attr(const Node *x, const char *name)
{
	const char *s = x->attrs.s, *end = s + x->attrs.n;
	Str none = {"", 0};
	while (s < end)
	{
		const char *n, *v;
		size_t len;
		char quote;
		while (s < end && (space(*s) || *s == '/'))
			s++;
		n = s;
		while (s < end && *s != '=' && !space(*s))
			s++;
		len = (size_t)(s - n);
		while (s < end && *s != '"' && *s != '\'')
			s++;
		if (s >= end)
			break;
		quote = *s++;
		v = s;
		while (s < end && *s != quote)
			s++;
		if (len == strlen(name) && !memcmp(n, name, len))
		{
			Str r;
			r.s = v;
			r.n = (size_t)(s - v);
			return r;
		}
		s++;
	}
	return none;
}

static int parse(Dae *d, const char *p, const char *end)
{
	unsigned int at = NONE;
	while (p < end)
	{
		const char *s = memchr(p, '<', (size_t)(end - p)), *q, *stop = NULL;
		char quote = 0;
		if (!s || ++s >= end)
			break;
		if (at != NONE && d->node[at].child == NONE && !d->node[at].text.n)
		{
			d->node[at].text.s = p;
			d->node[at].text.n = (size_t)(s - 1 - p);
		}
		if (*s == '!' || *s == '?')
		{
			const char *close = end - s >= 3 && !memcmp(s, "!--", 3) ? "-->" : end - s >= 8 && !memcmp(s, "![CDATA[", 8) ? "]]>" : ">";
			const size_t n = strlen(close);
			for (q = s; (size_t)(end - q) >= n && memcmp(q, close, n); q++)
				;
			if ((size_t)(end - q) < n)
				break;
			p = q + n;
			continue;
		}
		for (q = s; q < end && (quote || *q != '>'); q++)
			if (quote)
				quote = *q == quote ? 0 : quote;
			else if (*q == '"' || *q == '\'')
				quote = *q;
		if (q >= end)
			break;
		p = q + 1;
		if (*s == '/')
		{
			if (at != NONE)
				at = d->node[at].parent;
			if (at == NONE)
				break;
			continue;
		}
		if (d->nn >= NONE - 1 || mesh_grow((void **)&d->node, &d->cn, d->nn, 1, sizeof(Node)) != MESH_OK)
			return MESH_ERR_MEMORY;
		{
			Node *x = &d->node[d->nn];
			memset(x, 0, sizeof(*x));
			x->parent = at;
			x->child = x->last = x->next = NONE;
			x->text.s = "";
			x->name.s = s;
			for (; s < q && !space(*s) && *s != '/'; s++)
				if (*s == ':')
					x->name.s = s + 1;
			x->name.n = (size_t)(s - x->name.s);
			x->attrs.s = s;
			x->attrs.n = (size_t)(q - s);
			if (q > s && q[-1] == '/')
				stop = q;
		}
		if (at != NONE)
		{
			if (d->node[at].last == NONE)
				d->node[at].child = (unsigned int)d->nn;
			else
				d->node[d->node[at].last].next = (unsigned int)d->nn;
			d->node[at].last = (unsigned int)d->nn;
		}
		if (!stop)
			at = (unsigned int)d->nn;
		d->nn++;
	}
	return d->nn ? MESH_OK : MESH_ERR_BITSTREAM;
}

static size_t hash(Str s)
{
	size_t h = 5381, i;
	for (i = 0; i < s.n; i++)
		h = h * 33 + (unsigned char)s.s[i];
	return h;
}

static int index_ids(Dae *d)
{
	size_t n = 0, i, h;
	for (i = 0; i < d->nn; i++)
		n += attr(&d->node[i], "id").n > 0;
	for (d->nid = 16; d->nid < n * 2; d->nid *= 2)
		;
	d->id = malloc(d->nid * sizeof(*d->id));
	if (!d->id)
		return MESH_ERR_MEMORY;
	memset(d->id, 255, d->nid * sizeof(*d->id));
	for (i = 0; i < d->nn; i++)
	{
		const Str s = attr(&d->node[i], "id");
		if (!s.n)
			continue;
		for (h = hash(s) & (d->nid - 1); d->id[h] != NONE; h = (h + 1) & (d->nid - 1))
			;
		d->id[h] = (unsigned int)i;
	}
	return MESH_OK;
}

/* The node of a given name that an address leads to: #id. */
static unsigned int find(const Dae *d, Str url, const char *name)
{
	size_t h;
	if (url.n && *url.s == '#')
	{
		url.s++;
		url.n--;
	}
	if (!url.n)
		return NONE;
	for (h = hash(url) & (d->nid - 1); d->id[h] != NONE; h = (h + 1) & (d->nid - 1))
	{
		const Node *x = &d->node[d->id[h]];
		const Str s = attr(x, "id");
		if (s.n == url.n && !memcmp(s.s, url.s, s.n) && eq(x->name, name))
			return d->id[h];
	}
	return NONE;
}

/* The next child of a given name, after another one or from the first. */
static unsigned int child(const Dae *d, unsigned int of, unsigned int after, const char *name)
{
	unsigned int i;
	if (of == NONE)
		return NONE;
	for (i = after == NONE ? d->node[of].child : d->node[after].next; i != NONE; i = d->node[i].next)
		if (eq(d->node[i].name, name))
			return i;
	return NONE;
}

static int numbers(Str s, double *v, int n)
{
	const char *p = s.s;
	int i;
	for (i = 0; i < n && mesh_number(&p, s.s + s.n, &v[i]); i++)
		;
	return i;
}

static size_t whole(Str s, size_t otherwise)
{
	double v;
	return numbers(s, &v, 1) && v >= 0 && v < 2147483647.0 ? (size_t)v : otherwise;
}

/* ---- transforms: 3 lines of 4, applied to columns ---- */

static void chain(double *r, const double *a, const double *b)
{
	double t[12];
	int i, j;
	for (i = 0; i < 3; i++)
		for (j = 0; j < 4; j++)
			t[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + (j == 3 ? a[i * 4 + 3] : 0);
	memcpy(r, t, sizeof(t));
}

static const double identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};

static void normalize(double *v)
{
	const double l = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	int i;
	for (i = 0; i < 3 && l > 0; i++)
		v[i] /= l;
}

static void cross(double *r, const double *a, const double *b)
{
	r[0] = a[1] * b[2] - a[2] * b[1];
	r[1] = a[2] * b[0] - a[0] * b[2];
	r[2] = a[0] * b[1] - a[1] * b[0];
}

static void transform(double *m, const Node *x)
{
	double v[16], t[12];
	int i, j;
	memcpy(t, identity, sizeof(t));
	if (eq(x->name, "matrix"))
	{
		if (numbers(x->text, v, 16) != 16)
			return;
		memcpy(t, v, sizeof(t));
	}
	else if (eq(x->name, "translate"))
	{
		if (numbers(x->text, v, 3) != 3)
			return;
		for (i = 0; i < 3; i++)
			t[i * 4 + 3] = v[i];
	}
	else if (eq(x->name, "scale"))
	{
		if (numbers(x->text, v, 3) != 3)
			return;
		for (i = 0; i < 3; i++)
			t[i * 5] = v[i];
	}
	else if (eq(x->name, "rotate"))
	{
		double c, s;
		if (numbers(x->text, v, 4) != 4)
			return;
		c = cos(v[3] * 3.14159265358979323846 / 180);
		s = sin(v[3] * 3.14159265358979323846 / 180);
		normalize(v);
		for (i = 0; i < 3; i++)
			for (j = 0; j < 3; j++)
				t[i * 4 + j] = v[i] * v[j] * (1 - c) + (i == j ? c : ((j - i + 3) % 3 == 1 ? -s : s) * v[3 - i - j]);
	}
	else if (eq(x->name, "lookat"))
	{
		double back[3], side[3], up[3];
		if (numbers(x->text, v, 9) != 9)
			return;
		for (i = 0; i < 3; i++)
			back[i] = v[i] - v[3 + i];
		normalize(back);
		cross(side, v + 6, back);
		normalize(side);
		cross(up, back, side);
		for (i = 0; i < 3; i++)
		{
			t[i * 4] = side[i];
			t[i * 4 + 1] = up[i];
			t[i * 4 + 2] = back[i];
			t[i * 4 + 3] = v[i];
		}
	}
	else
		return;
	chain(m, m, t);
}

/* ---- materials ---- */

/* A colour of an effect, that may be given further up under a name. */
static int color(const Dae *d, unsigned int of, unsigned int technique, double *c)
{
	unsigned int x = child(d, of, NONE, "color"), p;
	c[3] = 1;
	if (x != NONE)
		return numbers(d->node[x].text, c, 4) >= 3;
	x = child(d, of, NONE, "param");
	if (x == NONE)
		return 0;
	{
		const Str ref = attr(&d->node[x], "ref");
		unsigned int up;
		for (up = d->node[technique].parent; up != NONE; up = d->node[up].parent)
			for (p = child(d, up, NONE, "newparam"); p != NONE; p = child(d, up, p, "newparam"))
			{
				const Str sid = attr(&d->node[p], "sid");
				unsigned int v;
				if (sid.n != ref.n || memcmp(sid.s, ref.s, ref.n))
					continue;
				v = child(d, p, NONE, "float4");
				if (v == NONE)
					v = child(d, p, NONE, "float3");
				return v != NONE && numbers(d->node[v].text, c, 4) >= 3;
			}
	}
	return 0;
}

static int material(Dae *d, unsigned int node, unsigned int *mat)
{
	static const char *const models[] = {"phong", "lambert", "blinn", "constant"};
	unsigned int x, model = NONE, technique, k;
	MeshMaterial *m;
	double c[4], a = 1, see[4], v;
	size_t i;
	int err, known = 0;

	*mat = 0;
	if (node == NONE)
		return MESH_OK;
	for (i = 0; i < d->nm; i++)
		if (d->made[i].node == node)
		{
			*mat = d->made[i].mat;
			return MESH_OK;
		}
	x = child(d, node, NONE, "instance_effect");
	x = x == NONE ? NONE : find(d, attr(&d->node[x], "url"), "effect");
	x = child(d, x, NONE, "profile_COMMON");
	technique = child(d, x, NONE, "technique");
	for (k = 0; k < 4 && model == NONE; k++)
		model = child(d, technique, NONE, models[k]);
	if (model != NONE)
	{
		known = color(d, child(d, model, NONE, "diffuse"), technique, c);
		if (!known && child(d, model, NONE, "diffuse") == NONE)
			known = color(d, child(d, model, NONE, "emission"), technique, c);
		/* how much of it is seen; exporters disagree on which way it goes, and
		 * what would not be seen at all is drawn */
		x = child(d, model, NONE, "transparent");
		if (x != NONE && color(d, x, technique, see))
		{
			const int zero = eq(attr(&d->node[x], "opaque"), "RGB_ZERO");
			const unsigned int t = child(d, child(d, model, NONE, "transparency"), NONE, "float");
			v = 1;
			if (t != NONE)
				numbers(d->node[t].text, &v, 1);
			a = zero ? 1 - v * (0.2126 * see[0] + 0.7152 * see[1] + 0.0722 * see[2]) : v * see[3];
			if (!(a > 0.02 && a < 1))
				a = 1;
		}
	}
	err = mesh_grow((void **)&d->made, &d->cm, d->nm, 1, sizeof(Made));
	if (err == MESH_OK)
		err = mesh_grow((void **)&d->mesh->mat, &d->mesh->cmat, d->mesh->nmat, 1, sizeof(MeshMaterial));
	if (err != MESH_OK)
		return err;
	m = &d->mesh->mat[d->mesh->nmat];
	mesh_material_default(m);
	if (known)
	{
		for (k = 0; k < 3; k++)
			m->color[k] = (float)mesh_srgb8_to_linear((unsigned char)(!(c[k] > 0) ? 0 : c[k] >= 1 ? 255 : c[k] * 255 + 0.5));
		d->mesh->colored = 1;
	}
	m->color[3] = (float)a;
	m->alpha = a < 1 ? MESH_BLEND : MESH_OPAQUE;
	d->made[d->nm].node = node;
	d->made[d->nm++].mat = *mat = (unsigned int)d->mesh->nmat++;
	return MESH_OK;
}

/* ---- geometry ---- */

static int source(Dae *d, Str url, size_t *index)
{
	const unsigned int node = find(d, url, "source");
	unsigned int x;
	size_t i;
	Source *s;
	const char *p, *end;
	double v;
	int err;
	if (node == NONE)
		return MESH_ERR_BITSTREAM;
	for (i = 0; i < d->ns; i++)
		if (d->src[i].node == node)
		{
			*index = i;
			return MESH_OK;
		}
	err = mesh_grow((void **)&d->src, &d->cs, d->ns, 1, sizeof(Source));
	if (err != MESH_OK)
		return err;
	s = &d->src[d->ns];
	memset(s, 0, sizeof(*s));
	s->node = node;
	*index = d->ns++;
	x = child(d, node, NONE, "float_array");
	if (x != NONE)
		for (p = d->node[x].text.s, end = p + d->node[x].text.n; mesh_number(&p, end, &v); s->n++)
		{
			err = mesh_grow((void **)&s->v, &s->cap, s->n, 1, sizeof(float));
			if (err != MESH_OK)
				return err;
			s->v[s->n] = (float)v;
		}
	x = child(d, child(d, node, NONE, "technique_common"), NONE, "accessor");
	s->stride = 3;
	if (x != NONE)
	{
		s->stride = whole(attr(&d->node[x], "stride"), 1);
		s->offset = whole(attr(&d->node[x], "offset"), 0);
	}
	s->count = s->stride && s->n > s->offset ? (s->n - s->offset + s->stride - (s->stride < 3 ? s->stride : 3)) / s->stride : 0;
	return MESH_OK;
}

typedef struct
{
	size_t src;
	size_t offset;
	int used;
} Input;

typedef struct
{
	Input in[3];          /* place, normal, colour */
	size_t stride;        /* numbers for a corner */
	const double *to;
	double cof[9];        /* what turns the normals */
	unsigned int mat;
} Prim;

static int use(Dae *d, Prim *p, const Node *x, size_t offset)
{
	static const char *const names[3] = {"POSITION", "NORMAL", "COLOR"};
	const Str semantic = attr(x, "semantic");
	int k;
	for (k = 0; k < 3; k++)
		if (eq(semantic, names[k]) && !p->in[k].used)
		{
			const int err = source(d, attr(x, "source"), &p->in[k].src);
			if (err != MESH_OK)
				return err;
			p->in[k].offset = offset;
			p->in[k].used = 1;
		}
	return MESH_OK;
}

static int corner(Dae *d, const Prim *p, const size_t *index, unsigned int *at)
{
	const float *q[3] = {NULL, NULL, NULL};
	size_t width[3] = {0, 0, 0};
	MeshVertex *v;
	double t[3];
	int k, j, err;
	for (k = 0; k < 3; k++)
		if (p->in[k].used)
		{
			const Source *s = &d->src[p->in[k].src];
			const size_t i = index[p->in[k].offset];
			if (i >= s->count)
			{
				if (!k)
					return MESH_ERR_BITSTREAM;
				continue;
			}
			q[k] = s->v + s->offset + i * s->stride;
			width[k] = s->n - (size_t)(q[k] - s->v);
			if (s->stride < width[k])
				width[k] = s->stride;
			if (width[k] < 3)
			{
				if (!k)
					return MESH_ERR_BITSTREAM;
				q[k] = NULL;
			}
		}
	if (++d->corners > MAX_CORNERS)
		return MESH_ERR_MEMORY;
	*at = (unsigned int)d->mesh->nv;
	err = mesh_add_vertices(d->mesh, 1, &v);
	if (err != MESH_OK)
		return err;
	for (k = 0; k < 3; k++)
		v->p[k] = (float)(p->to[k * 4] * q[0][0] + p->to[k * 4 + 1] * q[0][1] + p->to[k * 4 + 2] * q[0][2] + p->to[k * 4 + 3]);
	if (q[1])
	{
		for (k = 0; k < 3; k++)
			t[k] = p->cof[k * 3] * q[1][0] + p->cof[k * 3 + 1] * q[1][1] + p->cof[k * 3 + 2] * q[1][2];
		normalize(t);
		for (k = 0; k < 3; k++)
			v->n[k] = (float)t[k];
	}
	if (q[2])
	{
		for (j = 0; j < 3 + (width[2] > 3); j++)
			v->c[j] = (unsigned char)(!(q[2][j] > 0) ? 0 : q[2][j] >= 1 ? 255 : q[2][j] * 255 + 0.5f);
		d->mesh->colored = 1;
	}
	return MESH_OK;
}

typedef enum { FAN, STRIP, TRIANGLES } Shape;

/* n corners from a list of indices: a polygon, a strip or triangles; n is 0 for as
 * many as there are. */
static int corners(Dae *d, const Prim *p, const char **s, const char *end, size_t n, Shape shape, int polygon)
{
	const size_t from = d->mesh->nt;
	unsigned int first = 0, last = 0, before = 0, at;
	size_t index[32], i, k;
	double v;
	int err;
	for (i = 0; !n || i < n; i++)
	{
		for (k = 0; k < p->stride; k++)
		{
			if (!mesh_number(s, end, &v))
				break;
			if (!(v >= 0 && v < 4294967295.0))
				return MESH_ERR_BITSTREAM;
			if (k < 32)
				index[k] = (size_t)v;
		}
		if (k < p->stride)
		{
			if (n)
				return MESH_ERR_BITSTREAM;
			break;
		}
		err = corner(d, p, index, &at);
		if (err != MESH_OK)
			return err;
		k = shape == TRIANGLES ? i % 3 : i;
		if (!k)
			first = at;
		else if (k >= 2)
		{
			err = shape == STRIP ? i & 1 ? mesh_add_triangle(d->mesh, last, before, at, p->mat) : mesh_add_triangle(d->mesh, before, last, at, p->mat)
			                     : mesh_add_triangle(d->mesh, first, last, at, p->mat);
			if (err != MESH_OK)
				return err;
		}
		before = last;
		last = at;
	}
	if (polygon && i > 3)
		mesh_cut_polygon(d->mesh, from);
	return MESH_OK;
}

/* The material that an instance gives to a name of its geometry. */
static unsigned int bound(const Dae *d, unsigned int instance, Str symbol)
{
	const unsigned int t = child(d, child(d, instance, NONE, "bind_material"), NONE, "technique_common");
	unsigned int x;
	if (!symbol.n)
		return NONE;
	for (x = child(d, t, NONE, "instance_material"); x != NONE; x = child(d, t, x, "instance_material"))
	{
		const Str s = attr(&d->node[x], "symbol");
		if (s.n == symbol.n && !memcmp(s.s, symbol.s, s.n))
			return find(d, attr(&d->node[x], "target"), "material");
	}
	/* some files name the material itself */
	return find(d, symbol, "material");
}

static int geometry(Dae *d, unsigned int geo, unsigned int instance, const double *to)
{
	const unsigned int mesh = child(d, geo, NONE, "mesh");
	unsigned int x, y;
	Prim p;
	int err = MESH_OK, i, j;
	if (mesh == NONE)
		return MESH_OK;
	memset(&p, 0, sizeof(p));
	p.to = to;
	for (i = 0; i < 3; i++)
		for (j = 0; j < 3; j++)
		{
			const int a = (i + 1) % 3, b = (i + 2) % 3, u = (j + 1) % 3, w = (j + 2) % 3;
			p.cof[i * 3 + j] = to[a * 4 + u] * to[b * 4 + w] - to[a * 4 + w] * to[b * 4 + u];
		}
	/* a mirror turns the cofactors over */
	if (to[0] * p.cof[0] + to[1] * p.cof[1] + to[2] * p.cof[2] < 0)
		for (i = 0; i < 9; i++)
			p.cof[i] = -p.cof[i];
	for (x = d->node[mesh].child; x != NONE && err == MESH_OK; x = d->node[x].next)
	{
		const Str name = d->node[x].name;
		const char *s, *end, *c = NULL, *cend = NULL;
		size_t n;
		double v;
		const int list = eq(name, "polylist"), polygons = eq(name, "polygons"), fans = eq(name, "trifans"), strips = eq(name, "tristrips");
		if (!list && !polygons && !fans && !strips && !eq(name, "triangles"))
			continue;
		memset(p.in, 0, sizeof(p.in));
		p.stride = 1;
		/* what is given with the vertices comes last: a corner may have better */
		for (i = 0; i < 2 && err == MESH_OK; i++)
			for (y = child(d, x, NONE, "input"); y != NONE && err == MESH_OK; y = child(d, x, y, "input"))
			{
				const size_t offset = whole(attr(&d->node[y], "offset"), 0);
				unsigned int z, vs;
				if (offset >= 32)
					return MESH_ERR_BITSTREAM;
				if (offset >= p.stride)
					p.stride = offset + 1;
				if (!eq(attr(&d->node[y], "semantic"), "VERTEX"))
				{
					if (!i)
						err = use(d, &p, &d->node[y], offset);
					continue;
				}
				vs = i ? find(d, attr(&d->node[y], "source"), "vertices") : NONE;
				for (z = child(d, vs, NONE, "input"); z != NONE && err == MESH_OK; z = child(d, vs, z, "input"))
					err = use(d, &p, &d->node[z], offset);
			}
		if (err != MESH_OK)
			break;
		if (!p.in[0].used)
			continue;
		err = material(d, bound(d, instance, attr(&d->node[x], "material")), &p.mat);
		y = child(d, x, NONE, "vcount");
		if (y != NONE)
		{
			c = d->node[y].text.s;
			cend = c + d->node[y].text.n;
		}
		if (list && !c)
			continue;
		for (y = d->node[x].child; y != NONE && err == MESH_OK; y = d->node[y].next)
		{
			unsigned int z = y;
			/* a polygon with holes: its outline */
			if (eq(d->node[y].name, "ph"))
				z = child(d, y, NONE, "p");
			if (z == NONE || !eq(d->node[z].name, "p"))
				continue;
			s = d->node[z].text.s;
			end = s + d->node[z].text.n;
			if (!list)
			{
				err = corners(d, &p, &s, end, 0, strips ? STRIP : polygons || fans ? FAN : TRIANGLES, polygons);
				continue;
			}
			while (err == MESH_OK && mesh_number(&c, cend, &v))
			{
				if (!(v >= 0 && v < 1e7))
					return MESH_ERR_BITSTREAM;
				n = (size_t)v;
				if (n)
					err = corners(d, &p, &s, end, n, FAN, 1);
			}
		}
	}
	return err;
}

/* ---- the scene ---- */

/* A skin is where its bones are, and not where its node is. */
static int controller(Dae *d, unsigned int instance, const double *to)
{
	unsigned int y = find(d, attr(&d->node[instance], "url"), "controller");
	double bind[16], m[12];
	int skin = 0, k;
	memcpy(m, identity, sizeof(m));
	for (k = 0; k < 8 && y != NONE; k++)
	{
		unsigned int s = child(d, y, NONE, "skin");
		Str url;
		if (s != NONE)
		{
			const unsigned int b = child(d, s, NONE, "bind_shape_matrix");
			skin = 1;
			if (b != NONE && numbers(d->node[b].text, bind, 16) == 16)
				chain(m, m, bind);
		}
		else if ((s = child(d, y, NONE, "morph")) == NONE)
			break;
		url = attr(&d->node[s], "source");
		y = find(d, url, "geometry");
		if (y != NONE)
		{
			if (!skin)
				chain(m, to, m);
			return geometry(d, y, instance, m);
		}
		y = find(d, url, "controller");
	}
	return MESH_OK;
}

static int visit(Dae *d, unsigned int node, const double *above, int depth)
{
	double to[12];
	unsigned int x, y;
	int err = MESH_OK;
	if (depth > MAX_DEPTH || ++d->visits > MAX_VISITS)
		return MESH_ERR_BITSTREAM;
	memcpy(to, above, sizeof(to));
	for (x = d->node[node].child; x != NONE; x = d->node[x].next)
		transform(to, &d->node[x]);
	for (x = d->node[node].child; x != NONE && err == MESH_OK; x = d->node[x].next)
	{
		const Str name = d->node[x].name;
		if (eq(name, "node"))
			err = visit(d, x, to, depth + 1);
		else if (eq(name, "instance_node"))
		{
			y = find(d, attr(&d->node[x], "url"), "node");
			if (y != NONE)
				err = visit(d, y, to, depth + 1);
		}
		else if (eq(name, "instance_geometry"))
		{
			y = find(d, attr(&d->node[x], "url"), "geometry");
			if (y != NONE)
				err = geometry(d, y, x, to);
		}
		else if (eq(name, "instance_controller"))
			err = controller(d, x, to);
	}
	return err;
}

static int read_scene(Dae *d)
{
	const unsigned int root = 0;
	unsigned int x, y;
	double to[12];
	Str up;
	int err = MESH_OK;
	if (!eq(d->node[root].name, "COLLADA"))
		return MESH_ERR_BITSTREAM;
	memcpy(to, identity, sizeof(to));
	x = child(d, child(d, root, NONE, "asset"), NONE, "up_axis");
	if (x != NONE)
	{
		up = d->node[x].text;
		while (up.n && space(*up.s)) { up.s++; up.n--; }
		while (up.n && space(up.s[up.n - 1])) up.n--;
		d->mesh->z_up = eq(up, "Z_UP");
		if (eq(up, "X_UP"))
		{
			static const double turn[12] = {0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
			memcpy(to, turn, sizeof(to));
		}
	}
	x = child(d, child(d, root, NONE, "scene"), NONE, "instance_visual_scene");
	y = x == NONE ? NONE : find(d, attr(&d->node[x], "url"), "visual_scene");
	if (y == NONE)
		y = child(d, child(d, root, NONE, "library_visual_scenes"), NONE, "visual_scene");
	if (y != NONE)
		err = visit(d, y, to, 0);
	/* a library of shapes and no scene */
	if (err == MESH_OK && !d->mesh->nt)
		for (x = child(d, root, NONE, "library_geometries"); x != NONE; x = child(d, root, x, "library_geometries"))
			for (y = child(d, x, NONE, "geometry"); y != NONE && err == MESH_OK; y = child(d, x, y, "geometry"))
				err = geometry(d, y, NONE, to);
	return err != MESH_OK ? err : d->mesh->nt ? MESH_OK : MESH_ERR_EMPTY;
}

static int digit(char c) { return c >= '0' && c <= '9'; }

/* A copy that can be read as it is of a file in UTF-16, or of one whose numbers
 * have a comma for a point, as the exporters of 3ds Max wrote them where the
 * language does. NULL when the file needs none. */
static int plain(const unsigned char *data, size_t size, char **copy, size_t *length)
{
	static const char list[] = "<float_array";
	const int wide = size >= 2 && ((data[0] == 0xFF && data[1] == 0xFE) || (data[0] == 0xFE && data[1] == 0xFF));
	size_t i, n = wide ? size / 2 - 1 : size;
	int commas = 0;
	char *s;
	*copy = NULL;
	if (!wide)
	{
		for (i = 0; i + sizeof(list) <= size && memcmp(data + i, list, sizeof(list) - 1); i++)
			;
		for (; i + 1 < size && data[i] != '>'; i++)
			;
		for (; i + 1 < size && data[i] != '<' && !commas; i++)
			commas = data[i] == ',' && digit((char)data[i + 1]);
		if (!commas)
			return MESH_OK;
	}
	s = malloc(n + 1);
	if (!s)
		return MESH_ERR_MEMORY;
	for (i = 0; i < n; i++)
	{
		if (wide)
		{
			const unsigned int c = data[2 + 2 * i + (data[0] == 0xFE)] | (unsigned int)data[3 + 2 * i - (data[0] == 0xFE)] << 8;
			s[i] = c < 128 ? (char)c : '?';
		}
		else
			s[i] = i && data[i] == ',' && digit((char)data[i - 1]) && i + 1 < n && digit((char)data[i + 1]) ? '.' : (char)data[i];
	}
	*copy = s;
	*length = n;
	return MESH_OK;
}

int mesh_read(Mesh *m, const unsigned char *data, size_t size)
{
	Dae d;
	size_t i;
	int err;
	char *copy;
	err = plain(data, size, &copy, &size);
	if (err != MESH_OK)
		return err;
	memset(&d, 0, sizeof(d));
	d.mesh = m;
	err = parse(&d, copy ? copy : (const char *)data, (copy ? copy : (const char *)data) + size);
	if (err == MESH_OK)
		err = index_ids(&d);
	if (err == MESH_OK)
		err = read_scene(&d);
	for (i = 0; i < d.ns; i++)
		free(d.src[i].v);
	free(d.node);
	free(d.id);
	free(d.src);
	free(d.made);
	free(copy);
	return err;
}

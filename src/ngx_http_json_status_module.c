/*
 * Copyright (c) 2026, Jochen Neumeister <joneum@FreeBSD.org>
 *
 * Use of this source code is governed by the BSD 2-Clause license that can
 * be found in the LICENSE file.
 */


#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>


#if !(NGX_STAT_STUB)
#error "the counters live behind NGX_STAT_STUB; the module's config sets it"
#endif


/*
 * The answer is written into a chain of buffers that grows as it is filled,
 * not into one buffer whose size was guessed beforehand.  Guessing would
 * mean walking the peer list twice, once to measure and once to write, and
 * between the two the list can change -- a peer can come or go with the
 * resolver.  A measurement that is already stale when it is used is how a
 * status page overflows its own buffer.
 */

#define NGX_HTTP_JSON_STATUS_CHUNK  2048

#define NGX_HTTP_JSON_STATUS_JSON        0
#define NGX_HTTP_JSON_STATUS_PROMETHEUS  1

#define NGX_HTTP_JSON_STATUS_PEER_UP     0
#define NGX_HTTP_JSON_STATUS_PEER_CONNS  1
#define NGX_HTTP_JSON_STATUS_PEER_WEIGHT 2
#define NGX_HTTP_JSON_STATUS_PEER_FAILS  3


typedef struct {
    ngx_uint_t  format;
} ngx_http_json_status_loc_conf_t;


typedef struct {
    ngx_http_request_t  *r;
    ngx_chain_t         *out;
    ngx_chain_t        **last;
    ngx_buf_t           *buf;
    off_t                len;
} ngx_http_json_status_writer_t;


/*
 * One per-peer metric family of the Prometheus answer.  The exposition
 * format wants HELP and TYPE once per family and every sample of a family
 * in one group, so the peers are walked once per family rather than once
 * with all families interleaved -- a strict parser rejects the latter.
 * All of them are gauges: nginx's "fails" falls back to zero after
 * fail_timeout, so it is not a counter and gets no _total.
 */

typedef struct {
    char        *name;
    char        *help;
    ngx_uint_t   field;
} ngx_http_json_status_prom_metric_t;


static ngx_http_json_status_prom_metric_t
    ngx_http_json_status_prom_peer_metrics[] =
{
    { "nginx_upstream_peer_up",
      "Whether the upstream peer is up (1) or marked down (0).",
      NGX_HTTP_JSON_STATUS_PEER_UP },

    { "nginx_upstream_peer_connections",
      "Active connections to the upstream peer.",
      NGX_HTTP_JSON_STATUS_PEER_CONNS },

    { "nginx_upstream_peer_weight",
      "Configured weight of the upstream peer.",
      NGX_HTTP_JSON_STATUS_PEER_WEIGHT },

    { "nginx_upstream_peer_fails",
      "Failed attempts of the upstream peer within the current fail_timeout.",
      NGX_HTTP_JSON_STATUS_PEER_FAILS },

    { NULL, NULL, 0 }
};


static u_char *ngx_http_json_status_reserve(
    ngx_http_json_status_writer_t *w, size_t need);
static void ngx_http_json_status_commit(ngx_http_json_status_writer_t *w,
    u_char *p);
static u_char *ngx_http_json_status_string(u_char *p, ngx_str_t *s);
static ngx_int_t ngx_http_json_status_upstreams(
    ngx_http_json_status_writer_t *w);
static ngx_int_t ngx_http_json_status_peers(ngx_http_json_status_writer_t *w,
    ngx_http_upstream_rr_peers_t *peers, ngx_uint_t backup, ngx_uint_t *first);
static u_char *ngx_http_json_status_prom_label(u_char *p, ngx_str_t *s);
static ngx_int_t ngx_http_json_status_prom_family(
    ngx_http_json_status_writer_t *w, ngx_http_json_status_prom_metric_t *m);
static ngx_int_t ngx_http_json_status_prometheus(
    ngx_http_json_status_writer_t *w, ngx_atomic_int_t ac, ngx_atomic_int_t ap,
    ngx_atomic_int_t hn, ngx_atomic_int_t rq, ngx_atomic_int_t rd,
    ngx_atomic_int_t wr, ngx_atomic_int_t wa);
static ngx_int_t ngx_http_json_status_handler(ngx_http_request_t *r);
static void *ngx_http_json_status_create_loc_conf(ngx_conf_t *cf);
static char *ngx_http_json_status(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);


static ngx_command_t  ngx_http_json_status_commands[] = {

    { ngx_string("json_status"),
      NGX_HTTP_LOC_CONF|NGX_CONF_NOARGS|NGX_CONF_TAKE1,
      ngx_http_json_status,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },

      ngx_null_command
};


static ngx_http_module_t  ngx_http_json_status_module_ctx = {
    NULL,                                  /* preconfiguration */
    NULL,                                  /* postconfiguration */

    NULL,                                  /* create main configuration */
    NULL,                                  /* init main configuration */

    NULL,                                  /* create server configuration */
    NULL,                                  /* merge server configuration */

    ngx_http_json_status_create_loc_conf,  /* create location configuration */
    NULL                                   /* merge location configuration */
};


ngx_module_t  ngx_http_json_status_module = {
    NGX_MODULE_V1,
    &ngx_http_json_status_module_ctx,      /* module context */
    ngx_http_json_status_commands,         /* module directives */
    NGX_HTTP_MODULE,                       /* module type */
    NULL,                                  /* init master */
    NULL,                                  /* init module */
    NULL,                                  /* init process */
    NULL,                                  /* init thread */
    NULL,                                  /* exit thread */
    NULL,                                  /* exit process */
    NULL,                                  /* exit master */
    NGX_MODULE_V1_PADDING
};


/*
 * Hands back a pointer with at least "need" bytes of room.  A chunk that is
 * too small for a single item is allocated at the size the item needs, so
 * there is no upper limit on the length of a server name.
 */

static u_char *
ngx_http_json_status_reserve(ngx_http_json_status_writer_t *w, size_t need)
{
    size_t        size;
    ngx_buf_t    *b;
    ngx_chain_t  *cl;

    if (w->buf != NULL && (size_t) (w->buf->end - w->buf->last) >= need) {
        return w->buf->last;
    }

    size = need > NGX_HTTP_JSON_STATUS_CHUNK
           ? need : NGX_HTTP_JSON_STATUS_CHUNK;

    b = ngx_create_temp_buf(w->r->pool, size);
    if (b == NULL) {
        return NULL;
    }

    b->memory = 1;

    cl = ngx_alloc_chain_link(w->r->pool);
    if (cl == NULL) {
        return NULL;
    }

    cl->buf = b;
    cl->next = NULL;

    *w->last = cl;
    w->last = &cl->next;
    w->buf = b;

    return b->last;
}


static void
ngx_http_json_status_commit(ngx_http_json_status_writer_t *w, u_char *p)
{
    w->len += p - w->buf->last;
    w->buf->last = p;
}


/*
 * A JSON string.  Upstream names and server addresses come out of the
 * configuration, so a quote or a backslash in them is unlikely -- but a
 * status page that can be made to emit broken JSON by a configuration is
 * not a status page.  Worst case six bytes per input byte, which is what
 * the callers reserve.
 */

static u_char *
ngx_http_json_status_string(u_char *p, ngx_str_t *s)
{
    u_char  *d, *last;

    *p++ = '"';

    last = s->data + s->len;

    for (d = s->data; d < last; d++) {

        switch (*d) {

        case '"':
        case '\\':
            *p++ = '\\';
            *p++ = *d;
            break;

        case '\n':
            *p++ = '\\';
            *p++ = 'n';
            break;

        case '\r':
            *p++ = '\\';
            *p++ = 'r';
            break;

        case '\t':
            *p++ = '\\';
            *p++ = 't';
            break;

        default:
            if (*d < 0x20 || *d == 0x7f) {
                p = ngx_sprintf(p, "\\u%04Xi", (ngx_int_t) *d);
            } else {
                *p++ = *d;
            }
        }
    }

    *p++ = '"';

    return p;
}


static ngx_int_t
ngx_http_json_status_peers(ngx_http_json_status_writer_t *w,
    ngx_http_upstream_rr_peers_t *peers, ngx_uint_t backup, ngx_uint_t *first)
{
    u_char                       *p;
    size_t                        need;
    ngx_http_upstream_rr_peer_t  *peer;

    for (peer = peers->peer; peer; peer = peer->next) {

        need = sizeof("{\"server\":,\"name\":,\"weight\":,\"conns\":,"
                      "\"max_conns\":,\"fails\":,\"max_fails\":,"
                      "\"fail_timeout\":,\"down\":false,\"backup\":false},")
               + 2 + 6 * peer->server.len
               + 2 + 6 * peer->name.len
               + 6 * NGX_INT_T_LEN;

        p = ngx_http_json_status_reserve(w, need);
        if (p == NULL) {
            return NGX_ERROR;
        }

        if (!*first) {
            *p++ = ',';
        }
        *first = 0;

        p = ngx_cpymem(p, "{\"server\":", sizeof("{\"server\":") - 1);
        p = ngx_http_json_status_string(p, &peer->server);

        p = ngx_cpymem(p, ",\"name\":", sizeof(",\"name\":") - 1);
        p = ngx_http_json_status_string(p, &peer->name);

        p = ngx_sprintf(p, ",\"weight\":%i", peer->weight);
        p = ngx_sprintf(p, ",\"conns\":%ui", peer->conns);
        p = ngx_sprintf(p, ",\"max_conns\":%ui", peer->max_conns);
        p = ngx_sprintf(p, ",\"fails\":%ui", peer->fails);
        p = ngx_sprintf(p, ",\"max_fails\":%ui", peer->max_fails);
        p = ngx_sprintf(p, ",\"fail_timeout\":%T", peer->fail_timeout);

        p = ngx_cpymem(p, ",\"down\":", sizeof(",\"down\":") - 1);
        p = peer->down ? ngx_cpymem(p, "true", 4) : ngx_cpymem(p, "false", 5);

        p = ngx_cpymem(p, ",\"backup\":", sizeof(",\"backup\":") - 1);
        p = backup ? ngx_cpymem(p, "true", 4) : ngx_cpymem(p, "false", 5);

        *p++ = '}';

        ngx_http_json_status_commit(w, p);
    }

    return NGX_OK;
}


/*
 * Per-server numbers are only reported for an upstream that has a "zone".
 * Without one, us->peer.data is whatever the configured balancer put there,
 * and reading it as a round robin peer list is a guess.  With a zone, the
 * zone module itself builds that list in shared memory, so the read is
 * sound -- and the numbers are the only ones worth printing anyway, because
 * without shared memory every worker counts for itself.
 */

static ngx_int_t
ngx_http_json_status_upstreams(ngx_http_json_status_writer_t *w)
{
    u_char                        *p;
    size_t                         need;
    ngx_uint_t                     i, first, pfirst;
    ngx_http_upstream_srv_conf_t  **uscfp, *uscf;
    ngx_http_upstream_rr_peers_t   *peers;
    ngx_http_upstream_main_conf_t  *umcf;

    umcf = ngx_http_get_module_main_conf(w->r, ngx_http_upstream_module);
    uscfp = umcf->upstreams.elts;

    first = 1;

    for (i = 0; i < umcf->upstreams.nelts; i++) {
        uscf = uscfp[i];

        /* proxy_pass with a literal host registers an upstream of its own,
         * named after the host -- and it does have a server, so counting
         * them does not tell the two apart.  NGX_HTTP_UPSTREAM_CREATE does:
         * only the "upstream" directive sets it. */

        if (!(uscf->flags & NGX_HTTP_UPSTREAM_CREATE)) {
            continue;
        }

        need = sizeof("{\"zone\":false,\"peers\":[]},") + 2
               + 6 * uscf->host.len;

        p = ngx_http_json_status_reserve(w, need);
        if (p == NULL) {
            return NGX_ERROR;
        }

        if (!first) {
            *p++ = ',';
        }
        first = 0;

        p = ngx_http_json_status_string(p, &uscf->host);

        if (uscf->shm_zone == NULL || uscf->peer.data == NULL) {
            p = ngx_cpymem(p, ":{\"zone\":false,\"peers\":[]}",
                           sizeof(":{\"zone\":false,\"peers\":[]}") - 1);
            ngx_http_json_status_commit(w, p);
            continue;
        }

        p = ngx_cpymem(p, ":{\"zone\":true,\"peers\":[",
                       sizeof(":{\"zone\":true,\"peers\":[") - 1);
        ngx_http_json_status_commit(w, p);

        peers = uscf->peer.data;
        pfirst = 1;

        ngx_http_upstream_rr_peers_rlock(peers);

        if (ngx_http_json_status_peers(w, peers, 0, &pfirst) != NGX_OK) {
            ngx_http_upstream_rr_peers_unlock(peers);
            return NGX_ERROR;
        }

        if (peers->next
            && ngx_http_json_status_peers(w, peers->next, 1, &pfirst)
               != NGX_OK)
        {
            ngx_http_upstream_rr_peers_unlock(peers);
            return NGX_ERROR;
        }

        ngx_http_upstream_rr_peers_unlock(peers);

        p = ngx_http_json_status_reserve(w, sizeof("]}"));
        if (p == NULL) {
            return NGX_ERROR;
        }

        p = ngx_cpymem(p, "]}", sizeof("]}") - 1);
        ngx_http_json_status_commit(w, p);
    }

    return NGX_OK;
}


/*
 * A Prometheus label value.  The exposition format escapes only three
 * characters there -- backslash, double quote and newline -- so the worst
 * case is two bytes per input byte, which is what the callers reserve.
 */

static u_char *
ngx_http_json_status_prom_label(u_char *p, ngx_str_t *s)
{
    u_char  *d, *last;

    last = s->data + s->len;

    for (d = s->data; d < last; d++) {

        switch (*d) {

        case '\\':
        case '"':
            *p++ = '\\';
            *p++ = *d;
            break;

        case '\n':
            *p++ = '\\';
            *p++ = 'n';
            break;

        default:
            *p++ = *d;
        }
    }

    return p;
}


/*
 * One metric family over the peers of every upstream that has a zone, under
 * the same rules as the JSON answer: only "upstream" blocks, and only with
 * shared memory, where the numbers are the ones of all workers together.
 */

static ngx_int_t
ngx_http_json_status_prom_family(ngx_http_json_status_writer_t *w,
    ngx_http_json_status_prom_metric_t *m)
{
    u_char                         *p;
    size_t                          need, nlen;
    ngx_int_t                       value;
    ngx_uint_t                      i, k;
    ngx_http_upstream_rr_peer_t    *peer;
    ngx_http_upstream_rr_peers_t   *peers, *list;
    ngx_http_upstream_srv_conf_t  **uscfp, *uscf;
    ngx_http_upstream_main_conf_t  *umcf;

    nlen = ngx_strlen(m->name);

    need = sizeof("# HELP  \n# TYPE  gauge\n") + 2 * nlen
           + ngx_strlen(m->help);

    p = ngx_http_json_status_reserve(w, need);
    if (p == NULL) {
        return NGX_ERROR;
    }

    p = ngx_sprintf(p, "# HELP %s %s\n# TYPE %s gauge\n",
                    m->name, m->help, m->name);
    ngx_http_json_status_commit(w, p);

    umcf = ngx_http_get_module_main_conf(w->r, ngx_http_upstream_module);
    uscfp = umcf->upstreams.elts;

    for (i = 0; i < umcf->upstreams.nelts; i++) {
        uscf = uscfp[i];

        if (!(uscf->flags & NGX_HTTP_UPSTREAM_CREATE)
            || uscf->shm_zone == NULL || uscf->peer.data == NULL)
        {
            continue;
        }

        peers = uscf->peer.data;

        ngx_http_upstream_rr_peers_rlock(peers);

        for (k = 0; k < 2; k++) {

            list = (k == 0) ? peers : peers->next;

            if (list == NULL) {
                continue;
            }

            for (peer = list->peer; peer; peer = peer->next) {

                need = nlen
                       + sizeof("{upstream=\"\",server=\"\",addr=\"\","
                                "backup=\"false\"} \n")
                       + 2 * uscf->host.len + 2 * peer->server.len
                       + 2 * peer->name.len + NGX_INT_T_LEN;

                p = ngx_http_json_status_reserve(w, need);
                if (p == NULL) {
                    ngx_http_upstream_rr_peers_unlock(peers);
                    return NGX_ERROR;
                }

                switch (m->field) {

                case NGX_HTTP_JSON_STATUS_PEER_UP:
                    value = peer->down ? 0 : 1;
                    break;

                case NGX_HTTP_JSON_STATUS_PEER_CONNS:
                    value = (ngx_int_t) peer->conns;
                    break;

                case NGX_HTTP_JSON_STATUS_PEER_WEIGHT:
                    value = peer->weight;
                    break;

                default: /* NGX_HTTP_JSON_STATUS_PEER_FAILS */
                    value = (ngx_int_t) peer->fails;
                    break;
                }

                p = ngx_cpymem(p, m->name, nlen);

                p = ngx_cpymem(p, "{upstream=\"", sizeof("{upstream=\"") - 1);
                p = ngx_http_json_status_prom_label(p, &uscf->host);

                p = ngx_cpymem(p, "\",server=\"", sizeof("\",server=\"") - 1);
                p = ngx_http_json_status_prom_label(p, &peer->server);

                p = ngx_cpymem(p, "\",addr=\"", sizeof("\",addr=\"") - 1);
                p = ngx_http_json_status_prom_label(p, &peer->name);

                p = k ? ngx_cpymem(p, "\",backup=\"true\"} ",
                                   sizeof("\",backup=\"true\"} ") - 1)
                      : ngx_cpymem(p, "\",backup=\"false\"} ",
                                   sizeof("\",backup=\"false\"} ") - 1);

                p = ngx_sprintf(p, "%i\n", value);

                ngx_http_json_status_commit(w, p);
            }
        }

        ngx_http_upstream_rr_peers_unlock(peers);
    }

    return NGX_OK;
}


/*
 * The Prometheus text exposition format, version 0.0.4.  The connection
 * counts that go up and down are gauges; accepted, handled and requests
 * only ever grow, so they are counters and carry _total.
 */

static ngx_int_t
ngx_http_json_status_prometheus(ngx_http_json_status_writer_t *w,
    ngx_atomic_int_t ac, ngx_atomic_int_t ap, ngx_atomic_int_t hn,
    ngx_atomic_int_t rq, ngx_atomic_int_t rd, ngx_atomic_int_t wr,
    ngx_atomic_int_t wa)
{
    u_char                              *p;
    ngx_http_json_status_prom_metric_t  *m;

#define NGX_HTTP_JSON_STATUS_PROM_GLOBAL                                      \
    "# HELP nginx_connections_active Active client connections, waiting "     \
    "ones included.\n"                                                        \
    "# TYPE nginx_connections_active gauge\n"                                 \
    "nginx_connections_active %uA\n"                                          \
    "# HELP nginx_connections_reading Connections whose request header is "   \
    "being read.\n"                                                           \
    "# TYPE nginx_connections_reading gauge\n"                                \
    "nginx_connections_reading %uA\n"                                         \
    "# HELP nginx_connections_writing Connections whose response is being "   \
    "written.\n"                                                              \
    "# TYPE nginx_connections_writing gauge\n"                                \
    "nginx_connections_writing %uA\n"                                         \
    "# HELP nginx_connections_waiting Idle keepalive connections.\n"          \
    "# TYPE nginx_connections_waiting gauge\n"                                \
    "nginx_connections_waiting %uA\n"                                         \
    "# HELP nginx_connections_accepted_total Accepted client connections.\n"  \
    "# TYPE nginx_connections_accepted_total counter\n"                       \
    "nginx_connections_accepted_total %uA\n"                                  \
    "# HELP nginx_connections_handled_total Handled client connections.\n"    \
    "# TYPE nginx_connections_handled_total counter\n"                        \
    "nginx_connections_handled_total %uA\n"                                   \
    "# HELP nginx_http_requests_total Client requests.\n"                     \
    "# TYPE nginx_http_requests_total counter\n"                              \
    "nginx_http_requests_total %uA\n"

    p = ngx_http_json_status_reserve(w, sizeof(NGX_HTTP_JSON_STATUS_PROM_GLOBAL)
                                        + 7 * NGX_ATOMIC_T_LEN);
    if (p == NULL) {
        return NGX_ERROR;
    }

    p = ngx_sprintf(p, NGX_HTTP_JSON_STATUS_PROM_GLOBAL,
                    ac, rd, wr, wa, ap, hn, rq);

#undef NGX_HTTP_JSON_STATUS_PROM_GLOBAL

    ngx_http_json_status_commit(w, p);

    for (m = ngx_http_json_status_prom_peer_metrics; m->name; m++) {
        if (ngx_http_json_status_prom_family(w, m) != NGX_OK) {
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_json_status_handler(ngx_http_request_t *r)
{
    u_char                        *p;
    size_t                         need;
    ngx_int_t                      rc;
    ngx_atomic_int_t                  ac, ap, hn, rq, rd, wr, wa;
    ngx_http_json_status_writer_t     w;
    ngx_http_json_status_loc_conf_t  *jlcf;

    if (!(r->method & (NGX_HTTP_GET|NGX_HTTP_HEAD))) {
        return NGX_HTTP_NOT_ALLOWED;
    }

    rc = ngx_http_discard_request_body(r);

    if (rc != NGX_OK) {
        return rc;
    }

    ngx_memzero(&w, sizeof(ngx_http_json_status_writer_t));
    w.r = r;
    w.last = &w.out;

    ac = *ngx_stat_active;
    ap = *ngx_stat_accepted;
    hn = *ngx_stat_handled;
    rq = *ngx_stat_requests;
    rd = *ngx_stat_reading;
    wr = *ngx_stat_writing;
    wa = *ngx_stat_waiting;

    jlcf = ngx_http_get_module_loc_conf(r, ngx_http_json_status_module);

    if (jlcf->format == NGX_HTTP_JSON_STATUS_PROMETHEUS) {

        if (ngx_http_json_status_prometheus(&w, ac, ap, hn, rq, rd, wr, wa)
            != NGX_OK)
        {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        r->headers_out.content_type_len =
                         sizeof("text/plain; version=0.0.4; charset=utf-8") - 1;
        ngx_str_set(&r->headers_out.content_type,
                    "text/plain; version=0.0.4; charset=utf-8");

        goto send;
    }

    need = sizeof("{\"nginx\":{\"version\":\"" NGINX_VERSION "\",\"pid\":},"
                  "\"connections\":{\"active\":,\"accepted\":,\"handled\":,"
                  "\"reading\":,\"writing\":,\"waiting\":},"
                  "\"requests\":{\"total\":},\"upstreams\":{")
           + NGX_INT_T_LEN + 7 * NGX_ATOMIC_T_LEN;

    p = ngx_http_json_status_reserve(&w, need);
    if (p == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    p = ngx_sprintf(p, "{\"nginx\":{\"version\":\"" NGINX_VERSION "\""
                       ",\"pid\":%P}", ngx_pid);

    p = ngx_sprintf(p, ",\"connections\":{\"active\":%uA,\"accepted\":%uA"
                       ",\"handled\":%uA,\"reading\":%uA,\"writing\":%uA"
                       ",\"waiting\":%uA}", ac, ap, hn, rd, wr, wa);

    p = ngx_sprintf(p, ",\"requests\":{\"total\":%uA}", rq);

    p = ngx_cpymem(p, ",\"upstreams\":{", sizeof(",\"upstreams\":{") - 1);

    ngx_http_json_status_commit(&w, p);

    if (ngx_http_json_status_upstreams(&w) != NGX_OK) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    p = ngx_http_json_status_reserve(&w, sizeof("}}\n"));
    if (p == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    p = ngx_cpymem(p, "}}\n", sizeof("}}\n") - 1);
    ngx_http_json_status_commit(&w, p);

    r->headers_out.content_type_len = sizeof("application/json") - 1;
    ngx_str_set(&r->headers_out.content_type, "application/json");

send:

    r->headers_out.status = NGX_HTTP_OK;
    r->headers_out.content_length_n = w.len;
    r->headers_out.content_type_lowcase = NULL;

    w.buf->last_buf = (r == r->main) ? 1 : 0;
    w.buf->last_in_chain = 1;

    rc = ngx_http_send_header(r);

    if (rc == NGX_ERROR || rc > NGX_OK || r->header_only) {
        return rc;
    }

    return ngx_http_output_filter(r, w.out);
}


static void *
ngx_http_json_status_create_loc_conf(ngx_conf_t *cf)
{
    ngx_http_json_status_loc_conf_t  *jlcf;

    jlcf = ngx_pcalloc(cf->pool, sizeof(ngx_http_json_status_loc_conf_t));
    if (jlcf == NULL) {
        return NULL;
    }

    jlcf->format = NGX_HTTP_JSON_STATUS_JSON;

    return jlcf;
}


/*
 * "json_status;" answers JSON, as it always did; "json_status prometheus;"
 * answers the same numbers in the Prometheus text format.  No merge: the
 * format belongs to the location the handler is installed in, and a nested
 * location without the directive has no handler of this module at all.
 */

static char *
ngx_http_json_status(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_json_status_loc_conf_t *jlcf = conf;

    ngx_str_t                 *value;
    ngx_http_core_loc_conf_t  *clcf;

    if (cf->args->nelts == 2) {
        value = cf->args->elts;

        if (ngx_strcmp(value[1].data, "json") == 0) {
            jlcf->format = NGX_HTTP_JSON_STATUS_JSON;

        } else if (ngx_strcmp(value[1].data, "prometheus") == 0) {
            jlcf->format = NGX_HTTP_JSON_STATUS_PROMETHEUS;

        } else {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "invalid value \"%V\", it must be "
                               "\"json\" or \"prometheus\"", &value[1]);
            return NGX_CONF_ERROR;
        }
    }

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    clcf->handler = ngx_http_json_status_handler;

    return NGX_CONF_OK;
}

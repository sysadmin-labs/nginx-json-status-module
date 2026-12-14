About
=====

[![Build & Test][build-test-badge]][build-test-link]
[![FreeBSD][freebsd-badge]][freebsd-link]
[![A/UBSan][sanitizers-badge]][sanitizers-link]
[![Valgrind][valgrind-badge]][valgrind-link]
[![Reload][reload-badge]][reload-link]
[![CodeQL][codeql-badge]][codeql-link]
[![Lint][lint-badge]][lint-link]

nginx-json-status-module - nginx's connection and request counters, and the
servers of every upstream, as one JSON object or as Prometheus metrics.

[build-test-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/build-test.yml/badge.svg
[build-test-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/build-test.yml
[freebsd-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/freebsd.yml/badge.svg
[freebsd-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/freebsd.yml
[sanitizers-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/sanitizers.yml/badge.svg
[sanitizers-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/sanitizers.yml
[valgrind-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/valgrind.yml/badge.svg
[valgrind-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/valgrind.yml
[reload-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/reload.yml/badge.svg
[reload-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/reload.yml
[codeql-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/codeql.yml/badge.svg
[codeql-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/codeql.yml
[lint-badge]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/lint.yml/badge.svg
[lint-link]: https://github.com/sysadmin-labs/nginx-json-status-module/actions/workflows/lint.yml

Status
======

In use.  The module builds against nginx 1.28.3, 1.30.5 and 1.31.6, both
statically and as a loadable object, and on each of them the endpoint
answers a JSON object that a parser accepts.  That is checked on Linux and
on FreeBSD.

What nginx itself offers is `stub_status`: seven numbers as plain text, and
nothing about the servers behind an upstream.  The control API that arrived
in nginx 1.31.5 is configuration and process control, not traffic
statistics.  This module fills the gap in between, and nothing else.

Configuration directives
========================

json_status
-----------

* **syntax**: `json_status [json | prometheus];`
* **default**: `json` when the argument is left out
* **context**: location

Answers the request with the status, as the JSON object below or, with
`prometheus`, in the Prometheus text exposition format, so the location can
be scraped directly.  `GET` and `HEAD` are answered, anything else with
`405`.  Any other argument is rejected when the configuration is read.

Output
======

```json
{
  "nginx": { "version": "1.30.5", "pid": 42172 },
  "connections": {
    "active": 1, "accepted": 1, "handled": 1,
    "reading": 0, "writing": 1, "waiting": 0
  },
  "requests": { "total": 1 },
  "upstreams": {
    "plain": { "zone": false, "peers": [] },
    "zoned": {
      "zone": true,
      "peers": [
        {
          "server": "127.0.0.1:18793", "name": "127.0.0.1:18793",
          "weight": 1, "conns": 0, "max_conns": 0,
          "fails": 0, "max_fails": 2, "fail_timeout": 7,
          "down": false, "backup": false
        }
      ]
    }
  }
}
```

The counters under `connections` and `requests` are nginx's own, the ones
`stub_status` prints.  They are per worker process unless nginx was built
with shared memory for them, which it is here.

`conns` is the number of requests a server is handling right now, `fails`
the number of failures counted inside the current `fail_timeout`.

Only an upstream declared with an `upstream` block appears.  A `proxy_pass`
with a literal host registers an upstream of its own, named after the host,
and that one is left out.

**Per-server numbers need a `zone`.** Without one, an upstream is reported
as `"zone": false` with an empty peer list, for two reasons.  The peer list
of an upstream without shared memory is private to each worker, so the
numbers would describe whichever worker happened to answer.  And without a
zone the list is whatever the configured balancer put there, which is not
something to read as a round robin peer list on the off chance.

Prometheus
----------

`json_status prometheus;` answers with
`Content-Type: text/plain; version=0.0.4; charset=utf-8`:

```
# HELP nginx_connections_active Active client connections, waiting ones included.
# TYPE nginx_connections_active gauge
nginx_connections_active 1
...
# HELP nginx_http_requests_total Client requests.
# TYPE nginx_http_requests_total counter
nginx_http_requests_total 6
# HELP nginx_upstream_peer_up Whether the upstream peer is up (1) or marked down (0).
# TYPE nginx_upstream_peer_up gauge
nginx_upstream_peer_up{upstream="backend",server="127.0.0.1:8081",addr="127.0.0.1:8081",backup="false"} 1
nginx_upstream_peer_up{upstream="backend",server="127.0.0.1:8082",addr="127.0.0.1:8082",backup="true"} 1
...
```

| Metric | Type | From |
|---|---|---|
| `nginx_connections_active`, `_reading`, `_writing`, `_waiting` | gauge | `connections` |
| `nginx_connections_accepted_total`, `_handled_total` | counter | `connections` |
| `nginx_http_requests_total` | counter | `requests` |
| `nginx_upstream_peer_up` | gauge | `down`, as 1 or 0 |
| `nginx_upstream_peer_connections` | gauge | `conns` |
| `nginx_upstream_peer_weight` | gauge | `weight` |
| `nginx_upstream_peer_fails` | gauge | `fails` |

The peer metrics carry the labels `upstream`, `server` (as configured),
`addr` (as resolved) and `backup`, and follow the same rule as the JSON
answer: only upstreams with a `zone`.  `fails` is a gauge, not a counter,
because nginx sets it back to zero once `fail_timeout` has passed.  Every
family is written with one `HELP` and one `TYPE` and its samples in one
group, which is what the Prometheus parser insists on, and a quote,
backslash or newline in a label value is escaped.

Sample configuration
====================

```nginx
http {
    upstream backend {
        zone backend 64k;
        server 127.0.0.1:8081 max_fails=2 fail_timeout=7s;
        server 127.0.0.1:8082 backup;
    }

    server {
        listen 127.0.0.1:8080;

        location /status {
            json_status;

            allow 127.0.0.1;
            deny all;
        }

        location /metrics {
            json_status prometheus;

            allow 127.0.0.1;
            deny all;
        }

        location / {
            proxy_pass http://backend;
        }
    }
}
```

Requirements
============

The counters live behind nginx's `NGX_STAT_STUB`, and so does the code in
nginx that increments them.  The module's `config` sets that define, so a
**static** build with `--add-module` needs nothing else.

A **loadable** build is different: the counters are symbols in the nginx
binary, and they are only there if that binary was built with
`--with-http_stub_status_module`.  The `config` refuses a loadable build
without it rather than producing a module that fails to load on an
undefined symbol.

Test Suite
==========

The suite is written against
[Test::Nginx](https://metacpan.org/pod/Test::Nginx):

```
ci/build.sh 1.31.6 /tmp/nginx-test
TEST_NGINX_BINARY=/tmp/nginx-test/sbin/nginx prove -r t/
```

`ci/reload.sh` reloads nginx eight times and after every one of them asks
the module for the zoned upstream again, because the peer list it reads
lives in shared memory that an earlier cycle allocated.

License
=======

BSD 2-Clause, see [LICENSE](LICENSE).

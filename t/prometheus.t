# vi:filetype=perl

# "json_status prometheus;" answers the same numbers in the Prometheus text
# exposition format.  A scraper rejects a family whose samples are split up
# or whose HELP/TYPE appears twice, so the cases look at whole lines in a
# row, not at single values.

use lib 'lib';
use Test::Nginx::Socket 'no_plan';

repeat_each(2);

run_tests();

__DATA__

=== TEST 1: the answer is Prometheus text, and says so
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
GET /metrics
--- response_headers
Content-Type: text/plain; version=0.0.4; charset=utf-8
--- response_body_like: # TYPE nginx_connections_active gauge\nnginx_connections_active \d+\n
--- no_error_log
[error]



=== TEST 2: connection counts are gauges, the growing ones counters
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
GET /metrics
--- response_body_like: # TYPE nginx_connections_waiting gauge\nnginx_connections_waiting \d+\n# HELP nginx_connections_accepted_total [^\n]+\n# TYPE nginx_connections_accepted_total counter\nnginx_connections_accepted_total \d+\n# HELP nginx_connections_handled_total [^\n]+\n# TYPE nginx_connections_handled_total counter\nnginx_connections_handled_total \d+\n# HELP nginx_http_requests_total [^\n]+\n# TYPE nginx_http_requests_total counter\nnginx_http_requests_total \d+\n
--- no_error_log
[error]



=== TEST 3: the request counter moves with every request
--- config
    location /metrics {
        json_status prometheus;
    }
--- pipelined_requests eval
["GET /metrics", "GET /metrics", "GET /metrics"]
--- response_body_like eval
[qr/nginx_http_requests_total [1-9]\d*\n/,
 qr/nginx_http_requests_total ([2-9]|\d{2,})\n/,
 qr/nginx_http_requests_total ([3-9]|\d{2,})\n/]
--- no_error_log
[error]



=== TEST 4: every peer of a zoned upstream, a down one at 0, the backup labelled
--- http_config
    upstream zoned {
        zone zoned 64k;
        server 127.0.0.1:18893 weight=3;
        server 127.0.0.1:18894 down;
        server 127.0.0.1:18895 backup;
    }
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
GET /metrics
--- response_body_like: # TYPE nginx_upstream_peer_up gauge\nnginx_upstream_peer_up\{upstream="zoned",server="127\.0\.0\.1:18893",addr="127\.0\.0\.1:18893",backup="false"\} 1\nnginx_upstream_peer_up\{upstream="zoned",server="127\.0\.0\.1:18894",addr="127\.0\.0\.1:18894",backup="false"\} 0\nnginx_upstream_peer_up\{upstream="zoned",server="127\.0\.0\.1:18895",addr="127\.0\.0\.1:18895",backup="true"\} 1\n
--- no_error_log
[error]



=== TEST 5: the configured weight
--- http_config
    upstream zoned {
        zone zoned 64k;
        server 127.0.0.1:18893 weight=3;
    }
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
GET /metrics
--- response_body_like: nginx_upstream_peer_weight\{upstream="zoned",server="127\.0\.0\.1:18893",addr="127\.0\.0\.1:18893",backup="false"\} 3\n
--- no_error_log
[error]



=== TEST 6: a quote and a backslash in an upstream name are escaped
--- http_config
    upstream "q\"x\\y" {
        zone qx 64k;
        server 127.0.0.1:18896;
    }
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
GET /metrics
--- response_body_like: nginx_upstream_peer_up\{upstream="q\\"x\\\\y",server="127\.0\.0\.1:18896"
--- no_error_log
[error]



=== TEST 7: an upstream without a zone has no peer samples
--- http_config
    upstream plain {
        server 127.0.0.1:18897;
    }
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
GET /metrics
--- response_body_unlike: upstream="plain"
--- no_error_log
[error]



=== TEST 8: "json" is the default spelled out
--- config
    location /status {
        json_status json;
    }
--- request
GET /status
--- response_headers
Content-Type: application/json
--- response_body_like: ^\{"nginx":\{.*\}\}$
--- no_error_log
[error]



=== TEST 9: only GET and HEAD are answered
--- config
    location /metrics {
        json_status prometheus;
    }
--- request
POST /metrics
--- error_code: 405
--- no_error_log
[error]



=== TEST 10: any other format is rejected at configuration time
--- config
    location /metrics {
        json_status yaml;
    }
--- must_die
--- error_log
invalid value "yaml", it must be "json" or "prometheus"

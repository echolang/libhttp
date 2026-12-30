# libhttp

Echo's standard library has files, streams, and threads. It does not have sockets. Sometimes your program still needs to *be* the HTTP server. This module is that missing piece: a listen socket, reactors, a worker pool, and a route table, with `Request` and `Response` as ordinary values.

The sockets are [libtcp](https://github.com/echolang/libtcp)'s. Parsing, routing, the reactors, and the threads are Echo, and the little C left is what an idle worker sleeps on. HTTPS is one more module and one more line ([below](#https)). There is no libcurl in here. libcurl is the client. This is the other direction.

## A complete pass

Let's look at a whole program, so the rest of the page has somewhere to sit:

```echo
use http::{Server, Request, Response};

Server $app = Server();

$app->get('/', function(Request $req) : Response {
    return Response(text: 'hello');
});

int32 $port = guard $app->listen('127.0.0.1', 8080) else ($e) {
    die("listen failed: {$e}");
}
```

That is the whole shape: one `Server`, some routes, and `listen`. A handler takes a `Request` and returns a `Response`.

`listen` binds, starts the workers, and runs the server on the calling thread. It returns the bound port after `stop()`, or an `Error` if bind failed. Port `0` is ephemeral, which is how the tests find a free one. A host with a colon is IPv6 (`::1`, `2001:db8::1`), and `::` takes IPv4 clients too. Names and IPv4 stay IPv4; `listen('', port)` is the IPv4 wildcard.

## Installing

From your project directory:

```bash
epm add echolang/libhttp
```

That writes a `#[requires:]` line and vendors the sources. The C shim travels with the module, so you never write a `#[cc:]` yourself.

It runs on darwin, linux and Windows x86_64: every target Echo ships a prebuilt for. The C underneath is POSIX on the first two and Win32 on Windows.

## Routes

You attach a handler with `on`, or with the verb methods that call it. `get`, `post`, `put`, `patch`, `del`, `head`, `options`. `del` rather than `delete`, which reads as a keyword in most of the languages nearby.

```echo
$app->get('/hello', function(Request $req) : Response {
    return Response(text: 'hello');
});

$app->post('/echo', function(Request $req) : Response {
    return Response(ok: $req->body);
});

$app->on(http::Method::other('COPY'), '/file', function(Request $req) : Response {
    return Response::noContent();
});
```

A verb this library does not name is still a route. `.other('COPY')` is that leftover.

First match wins, registration order. `{name}` is a whole path segment:

```echo
$app->get('/users/{id}', function(Request $req) : Response {
    string $id = $req->param('id') ?? '';

    return Response(text: $id);
});
```

`/users/{id}` matches `/users/7`. It does not match `/users/7/edit`, and it does not match `/users/` either: a param is a whole segment, and an empty one is not there.

The path is split on `/` first, then each segment is percent-decoded. `/users/a%20b` hands the handler `a b`, and `%2F` stays inside its segment instead of becoming a new one. A literal segment matches its decoded spelling too. `+` in a path is a plus; only the query string reads it as a space.

### Optional, rest, and checked

`{name}` is one whole segment. Three more shapes live in the same braces: one segment or none, everything left, and a segment that has to pass a check.

```echo
$app->get('/posts/{page?}', ...);          // /posts and /posts/2
$app->get('/files/{path*}', ...);          // /files, /files/a, /files/a/b/c
$app->get('/users/{id:number}', ...);      // /users/7, not /users/me
```

`{page?}` takes one segment or none. Left out, the param is not set, so the default goes where you read it: `$req->param('page') ?? '1'`. `/posts/` is still not `/posts`: an empty segment is not a missing one.

`{path*}` takes every segment left, zero or more, joined back with `/`. It is always set, `''` when the path stopped at it. `/{path*}` catches everything, `/` included. The segments were decoded first, so a `%2F` inside one reads like any other slash here. `$req->path` still has the raw bytes.

`{name:kind}` is one segment that has to pass a check. When it fails, that route is not a match and the next route gets its turn:

| Kind | Takes |
|---|---|
| `number` | ASCII digits, no sign |
| `alpha` | ASCII letters |
| `alphanum` | ASCII letters and digits |
| `uuid` | `8-4-4-4-12` hex, either case |
| `ulid` | 26 Crockford base32, either case, first digit `0`..`7` |
| `draft\|live` | exactly one of the listed values, as written |

The check runs on the decoded segment. It goes after the `?`: `{page?:number}`. A `{name*}` takes no check, since it has no one segment to check. There is no regex, because Echo has none to give.

`?` and `*` only go last. Registering `/a/{rest*}/b`, a kind that does not exist (`{id:numbr}`), or a name used twice stops the program at `on`, with the pattern in the message. A route that can never mean anything is a bug in the program, not a request to answer.

Order still decides. With a check, `/users/{id:number}` can sit in front of `/users/me`. A rest route goes last, or it answers for everything registered after it.

`listen` snapshots the table. A later `on` changes a copy nobody is looking at.

### HEAD

If you did not register HEAD, a matching GET handler runs and the body is stripped on the wire. The `Content-Length` is still the length GET would have sent. That is HTTP, not a courtesy.

### 404 and 405

No route matches the path: 404. The path matches a different method: 405 with `Allow`. You do not write those handlers. The server does.

## Middleware

Logging, auth, CORS, request IDs: things every request needs, and no handler should have to remember. `wrap` runs a function around all of them:

```echo
$app->wrap(function(Request $req, Next $next) : Response {
    time::instant $start = time::instant::now();
    Response $res = $next->run($req);

    std::io::print("{$req->method} {$req->path} {$res->status} {$start->elapsed()}\n");
    return $res;
});
```

The log line is one `print` with its `\n` inside, not an `echo`. Middleware runs on every worker at once, and `echo` writes a line and its newline as two separate writes, so two requests finishing together can come out as one joined line and a blank one. A single `print` is a single write, and lines stay whole.

`$next->run($req)` is the rest of the chain: the middleware registered after this one, then routing, then the handler. What it answers is the response, and you can change it on the way out. Not calling it is how a middleware answers on its own:

```echo
$app->wrap(function(Request $req, Next $next) : Response {
    if ($req->header('Authorization') == null) {
        return Response(401, 'Unauthorized');
    }

    return $next->run($req);
});
```

The first `wrap` is the outermost. It sees the request first and the response last. `wrap` rather than `use`, which Echo keeps for imports.

The chain ends in routing, so middleware sees every request that parsed, 404 and 405 included. That is what lets a CORS layer answer a preflight `OPTIONS` nobody registered, and a log line record a miss. It does not see a request that never parsed (400, 408, 413, 501, 505). There is no `Request` to hand it.

Params are filled by routing, after middleware ran, so `$req->param('id')` is empty in middleware and set in the handler. A middleware that rewrites `$req->path` before calling `$next->run` changes which route matches. Like routes, middleware is snapshotted at `listen`.

## Request

A `Request` exists when the bytes parsed. "Did the server start" and "was this request well-formed" are different questions. A truncated body, a missing Host on HTTP/1.1, a Content-Length that is not plain digits or disagrees with another, a header line with no colon or with whitespace before it (`Host : x`), a missing request line: those are 400s on that connection, not an `Error` from `listen`. HTTP/1.0 may omit Host.

```echo
$req->method          // http::Method
$req->path            // /search
$req->target          // /search?q=echo, as it arrived
$req->queryString     // q=echo
$req->query           // http::Query, a list of pairs
$req->headers         // http::Headers
$req->body            // string, binary safe
$req->peer            // 127.0.0.1:54321
$req->version         // HTTP/1.1
$req->secure          // true when it came over TLS
```

Helpers:

```echo
$req->header('Content-Type')    // string?, case-insensitive
$req->param('id')               // string?, from `{id}`, `{id?}`, `{id*}`
$req->query->get('page')        // string?, first value
```

A body comes one of two ways: a `Content-Length`, or `Transfer-Encoding: chunked`, which is how a client uploads something it has not finished producing. A chunked body is decoded as it arrives, and `$req->body` is the decoded bytes. The headers stay as they arrived, `Transfer-Encoding` included. Trailers are checked and then dropped. The decoded size counts against `maxBody`.

Chunked framing is read strictly. Every line ends in CRLF, a chunk size is at most 16 hex digits, and `chunked` has to be the last coding and appear once. A request that sends both `Transfer-Encoding` and `Content-Length` is a 400. Two servers that each believe a different one is how a request gets smuggled past the first. So is a `Transfer-Encoding` on HTTP/1.0, which has no transfer codings.

Headers are read just as strictly. A header name has to be a token, so a space, a colon or a control byte in one is a 400. So is whitespace before the first header, a CR or NUL inside a value, and a second `Host`. Empty lines before a request line are skipped, as RFC 9112 asks: some clients end a body with a stray CRLF.

Two refusals get their own status. A coding other than `chunked` (`gzip`, `identity`) is 501, since this server does not decode it. An `HTTP/x.y` other than `HTTP/1.0` and `HTTP/1.1` is 505.

`Expect: 100-continue` is answered for you. Once the head parses and the length fits `maxBody`, the server sends `HTTP/1.1 100 Continue` and then reads the body, so a client like curl does not sit out its own timeout first. A chunked upload gets its 100 too. A body that is too large gets its 413 instead of the 100. Any other `Expect` is 417. HTTP/1.0 has no 100, so its `Expect` is ignored.

The handler takes `Request` by value. That is a copy. It is also the type the compiler can store in a `function<Response(Request)>` without crashing. Shared mutable state does not live on the request. It lives on an `#[atomic]` class the closure captures, the same way `std::thread` tells you to share anything.

```echo
#[atomic]
public class Hits
{
    public atomic<int32> $n;

    public constructor()
    {
        $this->n = atomic<int32>(0);
    }
}

Hits $hits = Hits();

$app->get('/hits', function(Request $req) : Response {
    $hits->n->add(1);
    return Response(text: str::from($hits->n->load()));
});
```

## Response

Public fields. The handler fills them. Several construction paths are labelled constructors, and the parameterless ones are statics, which the leading dot reaches at a typed destination:

```echo
return Response(200, $body);
return Response(ok: $body);            // 200, no Content-Type of our own
return Response(text: 'hello');        // 200, text/plain; charset=utf-8
return Response(json: '{"ok":true}');  // 200, application/json. a string in, no libjson
return Response(html: $page);
return .notFound();                    // 404
return .badRequest();                  // 400
return .noContent();                   // 204
```

`notFound`, `badRequest`, and `noContent` are statics because there is no argument to label. A labelled constructor is not a static, so `return .text('hi');` does not compile: write `Response(text: 'hi')`.

```echo
Response $res = Response(text: 'hello');
$res->header('X-Request-Id', 'abc');
```

`$res->header($name, $value)` replaces. `$res->headers->add` keeps duplicates.

The serializer owns the framing. It writes `Content-Length` from the body, and whether the connection stays open. A `Content-Length`, `Transfer-Encoding`, `Connection`, or `Keep-Alive` you set yourself is dropped: a wrong length hangs the client, and whether a connection is kept is the server's call. 1xx, 204, and 304 are sent with no body and no length, whatever the body field holds. Every response carries a `Date` from the wall clock, unless you set one yourself, in which case yours goes out instead. A header whose name is empty or holds a colon, or whose name or value holds CR, LF, or NUL, is dropped rather than written: it would split the response or forge another header.

`"{$res}"` is the short form, `200 (5 bytes)`, which is useful in a log and useless as a parser.

### Keep-alive

A connection carries more than one request. HTTP/1.1 keeps it unless the client says `Connection: close`. HTTP/1.0 closes it unless the client says `Connection: keep-alive`, and then gets told yes, and for how long (`Keep-Alive: timeout=5`). Requests sent back to back without waiting (pipelining) are answered in order.

The server closes a kept connection after `idleTimeout` with nothing sent, after `maxRequests` requests, and once it is stopping. Any error response (400, 408, 413, and the rest) closes too. The last response on a connection says `Connection: close`, so the client knows before it tries another.

An idle connection costs a file descriptor, not a worker. See [Threads](#threads).

## Streaming

`$body` is a string, which is fine until the body is a 2 GB file, or a stream of events that never ends. For those, the handler hands over a callback instead, and the body is written while the response goes out:

```echo
$app->get('/numbers', function(Request $req) : Response {
    return Response(stream: function(Writer $w) : void {
        int32 $i = 0;

        while ($i < 1000 && $w->open()) {
            $w->write("{$i}\n");
            $i = $i + 1;
        }
    });
});
```

Over HTTP/1.1 that goes out chunked, and the connection is kept. An HTTP/1.0 client has no chunked coding, so it gets the bytes as they are and the close is the end of the body. When you know the length up front, say so. It goes out as `Content-Length`, bytes past it are dropped, and a stream that falls short closes the connection, since the client is still waiting for the rest:

```echo
return Response(stream: $fn, length: 1048576);
```

`write` buffers up to 4 KiB and sends when that fills. `flush` sends what is buffered now. A short stream of events can be written this way, but a stream that stays open belongs on an outlet (see [Server-sent events](#server-sent-events)), because this one holds a worker the whole time:

```echo
$app->get('/events', function(Request $req) : Response {
    Response $res = Response(stream: function(Writer $w) : void {
        int32 $tick = 0;

        while ($w->open()) {
            $w->write("data: {$tick}\n\n");
            $w->flush();
            thread::sleep(1000);
            $tick = $tick + 1;
        }
    });

    $res->header('Content-Type', 'text/event-stream');
    $res->header('Cache-Control', 'no-cache');
    return $res;
});
```

`open()` goes false once a write failed, meaning the client is gone, and once the server is stopping. A long stream should loop on it, so `stop()` is not left waiting on an endless one. `write` and `flush` answer the same thing as a `bool`.

Files are a stream with a known length:

```echo
return Response(file: '/srv/site/index.html');
```

That opens the file, sets `Content-Length` from its size and `Content-Type` from its extension, and sends it with `sendfile(2)`, straight from the page cache to the socket (a platform without it gets 64 KiB reads and writes instead). Windows has no `sendfile`, so there the file is read at its offset and sent, up to 256 KiB a step. From 64 KiB up, a client that stops taking bytes does not keep the worker: what the socket takes goes at once, and the rest of the file is finished by the reactor as the client makes room, the same as a big buffered response (see [Threads](#threads)). A missing file or a directory is a 404, and one the process may not read is a 403, decided when the `Response` is built. The path is used as given. Keeping a request from naming something outside what you meant to serve (`..`, an absolute path) is the handler's job. Note that a `{path*}` param is percent-decoded, so `%2F` arrives as a real slash and `..` passes through as sent. A path with a NUL in it, which a decoded `%00` can put there, is a 404 rather than the file the name stops at.

A slice of a file is the same constructor with `offset` and `length`. The status stays 200 until the handler sets it, so a 206 is one assignment. `Content-Range` is set from the slice. A slice past the end is 416 with `Content-Range: bytes */size`. There is no `Range` header parser: reading that off the request and picking the slice is the handler's job.

```echo
$app->get('/clip', function(Request $req) : Response {
    Response $r = Response(file: '/srv/clip.bin', offset: 100, length: 100);
    $r->status = 206;
    return $r;
});
```

A HEAD, or a status that never has a body, sends the head and never runs the callback. A HEAD keeps the length when there is one.

A stream (other than a file) runs on the worker that answered the request, and holds it until the callback returns. An outlet and a websocket do not; see [Server-sent events](#server-sent-events) and [WebSockets](#websockets). So `workers` is also how many streams can run at once. It runs after the handler and every middleware have returned, so a middleware that times `$next->run` measures the handler, not the transfer. A stream's `$body` is ignored, and `$res->streamed()` says which kind a response is. The `Writer` only works during the callback. Keep no copy of it past the callback's return.

## Server-sent events

An event stream that stays open for minutes or hours should not hold a worker the whole time. `Response(events:)` writes the head, hands an `Outlet` to `onOpen`, and parks the connection on the reactor, the same way an open websocket waits there. Anything that keeps the outlet sends to it later, from any thread:

```echo
Feed $ticks = Feed();
Watchers $watching = Watchers();    // your own #[atomic] set of outlets

$ticks->onOpen(function(Outlet $o) : void {
    $watching->add($o);
    $o->send(Event('{"hello":true}', $event: 'welcome'));
});
$ticks->onClose(function(Outlet $o) : void {
    $watching->remove($o);
});

$app->get('/ticks', function(Request $req) : Response {
    return Response(events: $ticks);
});
```

`Event` is one message: `data` (each of its lines goes out as a `data:` line), and optionally `event`, `id` and `retry`. `send` answers false once the outlet is closed, the client is gone, or a send failed. `comment` sends a line clients ignore. `close` sends the last chunk and ends the connection; `onClose` runs once, shortly after, on a worker. `open()` says whether a send still reaches anyone. `$o->request` is the request that opened the stream, and `id()` a number no other outlet or socket of this `listen` has.

The head says `text/event-stream` and `Cache-Control: no-store` unless the response set them, and `X-Accel-Buffering: no` so a proxy does not hold events back. Over HTTP/1.1 each send is one chunk; HTTP/1.0 gets the bytes as they are and the close ends the stream. A HEAD gets the head alone and opens nothing.

A client of an event stream sends nothing more, so the reactor watches the connection for its end: the moment the client closes it, `onClose` runs, without waiting for the next send to fail. Every `beatInterval` (15 seconds by default, `$app->beatInterval(duration)`, zero for none) the reactor has a worker send a `: beat` comment, which keeps proxies from timing a quiet stream out. `stop()` closes every outlet and runs its `onClose` before `listen` returns.

A send goes out on the calling thread under the outlet's own lock, with the same 10 second send timeout as anything else. Sending to many clients from a request handler therefore waits on the slowest of them; hand broadcasts to a thread of your own.

## WebSockets

A stream talks one way. A chat, a live cursor, or a game needs the client to talk back on the same connection, without a new request each time. That is a websocket (RFC 6455): one HTTP request that asks to become something else, and then messages both ways until one side closes.

The hooks live on a `Channel`, and a route hands it out:

```echo
use http::{Channel, Message, Close, Socket};

Channel $echo = Channel();

$echo->onMessage(function(Socket $ws, Message $m) : void {
    match ($m) {
        Message::text($t) => {
            $ws->send(text: $t);
        },
        Message::binary($b) => {
            $ws->send(binary: $b);
        },
    }
});

$app->ws('/echo', $echo);
```

`ws` registers a GET route whose answer is the upgrade. The server does the handshake itself: a plain GET on that path gets `426 Upgrade Required`, a malformed attempt gets 400, and a `Sec-WebSocket-Version` other than 13 gets 426 with the version to retry with. The hooks only ever see a socket that opened.

There are three, and any of them may be left out. `onOpen` runs once the handshake is done. `onMessage` runs for every whole message, fragments already put together and text already checked as UTF-8. `onClose` runs once the connection is closed, however that happened: the client said goodbye, the server did, the client vanished, or the server is stopping. It runs exactly once for every socket whose `onOpen` ran, which is what lets a room keep an honest member list.

`Message` is `text` or `binary`, the only two kinds the protocol has. `Close` carries a `$code`, a `$reason`, and whether it was `$clean`, meaning the client sent a close frame. A client that vanished is 1006. One that closed with no code is 1005.

### Deciding per request

Because the upgrade is a response, everything a response can do before it goes out still works. Middleware runs first, so an auth layer that answers 401 refuses the socket too. A handler can look at the request and decline:

```echo
$app->get('/live', function(Request $req) : Response {
    if ($req->header('Authorization') == null) {
        return Response(401, 'Unauthorized');
    }

    return Response(websocket: $live, protocol: 'graphql-ws');
});
```

`protocol:` agrees on a subprotocol, and it goes back only if the client offered it in `Sec-WebSocket-Protocol`. Headers set on the response, a cookie say, go out with the 101. The handshake headers themselves are the server's. `$req->websocket()` says whether a request is a valid upgrade, so one route can serve a page and its socket.

### The Socket

`Socket` is one open connection, and it is safe to use from any thread. Keep it, hand it to a registry, send to it from a timer thread:

```echo
$ws->send(text: 'hi');           // false once it will not arrive
$ws->send(binary: $bytes);
$ws->ping();
$ws->close(4000, 'done');        // the closing handshake; nothing more goes out
$ws->open();                     // not closing, not broken, server not stopping
$ws->id();                       // unique per listen
$ws->request->param('room');     // the upgrade request, route params included
$ws->protocol;                   // the agreed subprotocol, or empty
```

### Rooms

Sending to many sockets is common enough to be here. A `Group` is a set of sockets that any thread can add to, remove from, and broadcast to:

```echo
Group $room = Group();

$chat->onOpen(function(Socket $ws) : void {
    $room->add($ws);
});

$chat->onMessage(function(Socket $ws, Message $m) : void {
    match ($m) {
        Message::text($t) => {
            $room->broadcast(text: $t);
        },
        else => {
        },
    }
});

$chat->onClose(function(Socket $ws, Close $c) : void {
    $room->remove($ws);
});
```

A broadcast sends to a snapshot, outside the group's lock, so a socket joining never waits on a slow one. It answers how many it reached, and drops a socket whose send failed. `examples/chat.eco` is the whole thing with a page to try it in two tabs.

### Where a socket lives

An open socket sits on the reactor, the same as an idle keep-alive connection. It costs a file descriptor, not a worker. When a whole message has arrived, `onMessage` runs on a worker, and the socket goes back to the reactor when it returns. So a thousand quiet sockets and four workers is fine. `workers` bounds how many hooks run at once, not how many sockets are open.

One socket's messages are handled in order, one at a time. Different sockets run in parallel. While a hook runs, that socket is not read, and TCP holds the rest back. A hook is borrowing a worker, so it should return. A socket that pushes on its own, a ticker say, pushes from its own thread through the `Socket` handle and loops on `open()`. Looping inside `onOpen` would keep a worker forever.

Sends block, under the same 10 second send timeout as everything else, and they are serialized per socket so two threads never interleave frames. A client that stops reading holds up whoever is sending to it, for that long and no longer. A broadcast to a room with one stalled member is only as fast as that member.

```echo
$app->maxMessage(1024 * 1024);             // default 1 MiB, then 1009
$app->pingInterval(.secs(30));             // default 30 seconds, .secs(0) never pings
```

A message past `maxMessage` is refused from its frame header, before the payload is read, and the socket closes with 1009. A socket that is quiet for `pingInterval` gets a ping. One that stays quiet for another interval is closed, and `onClose` sees 1006. After the server sends a close, it waits up to 5 seconds for the client's before closing anyway. `stop()` sends every open socket a 1001 and runs its `onClose` before `listen` returns. Every open socket counts toward `maxConnections`.

The protocol is read strictly, the way RFC 6455 says a server must. An unmasked frame from a client, a reserved bit with no extension to claim it, an unknown opcode, a fragmented or oversized control frame, a continuation with nothing to continue: those close with 1002. Text that is not UTF-8 closes with 1007. No extensions are offered, so there is no `permessage-deflate` yet.

## Tunnels

A websocket here is libhttp's own: it reads the frames and hands your hooks whole messages. A reverse proxy needs the opposite. Its upstream does the handshake, and the proxy has to pass the upstream's `101` and every byte after it through untouched. `Response(tunnel:)` hands the connection over raw:

```echo
$app->get('/ws', function(Request $req) : Response {
    return Response(tunnel: function(RawConn $raw) : void {
        // write the head yourself: libhttp sends nothing for this response
        if (!$raw->write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n", 10000)) {
            return;
        }

        string $chunk = '';
        result<usize?, TunnelError> $got = $raw->read($chunk, 65536, 30000);
        // ... copy to the upstream and back, until either side ends
    });
});
```

The callback runs on a thread of its own, so the worker goes back to the pool at once, and an open tunnel holds no worker. Decide in the handler, before you return the tunnel, whether there is one at all: the handler still runs on a worker, and anything else it returns is an ordinary response.

- **The head is the callback's.** Nothing of the response goes out, its status and headers included.
- **Bytes the client sent right behind the request head** are what the first reads hand out, before anything new off the socket.
- **`read(into, most, ms)`** answers how many bytes, null when `ms` ran out first, or `.eof`, `.closed` (this side closed it, or the server is stopping) and `.broken`. **`write(bytes, ms)`** is false once it could not send everything within `ms`. One thread may read while another writes, which is how a proxy copies both ways.
- **`close()`** shuts both directions and wakes a read or write blocked on another thread. The file descriptor itself closes when the callback returns, never earlier, so its number cannot go to another connection while a thread still uses it. `shutdownWrite()` tells the client nothing more comes.
- **The callback always runs exactly once.** When the server is stopping, or no thread can be started, it runs on the worker with the tunnel already closed, so whatever it holds (an upstream connection, a counter) is let go by the same code.
- **`stop()` closes every open tunnel**, and `listen` returns only once each callback has. A tunnel counts toward `maxConnections` until its callback returns.

A tunnel costs a thread for as long as it is open, and a proxy copying both ways usually spends a second one. `Response(handoff:)` below is the same takeover without any thread, for a proxy that runs an event loop of its own. Tunnels stay as they are for code that wants to block.

## HTTPS

[libtls](https://github.com/echolang/libtls) turns an accepted connection into a TLS one. Add it to your application, give the server a certificate, and listen:

```echo
$tls = guard tls::Server::load(certificate: 'fullchain.pem', key: 'privkey.pem') else ($e) {
    die("{$e}");
}

$app->secure($tls);

int32 $port = guard $app->listen('0.0.0.0', 443) else ($e) {
    die("listen failed: {$e}");
}
```

Nothing else changes. Routes, streams, event streams, websockets (`wss://`), tunnels and handoffs work the same, and `$req->secure` is true, for a cookie that wants `Secure`. An application that does not need TLS never compiles it.

After a renewal, `$tls->reload()` reads the files again. New connections get the new certificate, open ones keep going, and the server does not restart.

One `Server` listens on one address, so sending plain HTTP to HTTPS is a second one:

```echo
Server $plain = Server();

$plain->workers(1);
$plain->wrap(function(Request $req, Next $next) : Response {
    string $path = '/';

    if ($req->target->starts('/')) {
        $path = $req->target;
    }

    Response $moved = Response(308, '');

    $moved->header('Location', "https://example.com{$path}");
    return $moved;
});
```

Run its `listen` on a thread of its own. `examples/https` is the whole program.

- **A handshake has `headerTimeout`** to finish. One that fails or runs out of time is closed without an answer, and so is plain HTTP sent to the HTTPS port.
- **A full server closes a TLS connection** instead of answering 503, since the 503 would cost the handshake there is no room for.
- **Handshakes run on the workers.** Signing takes long enough to hold up a reactor.
- **Behind a proxy that ends TLS itself**, `$req->secure` is false. Read the header your proxy sets.

`secure` takes any `tcp::Acceptor`, so libhttp does not know about libtls, or any TLS at all.

## Handoff

`Response(handoff:)` gives the connection itself to code that already has an event loop. The callback runs inline on the worker, nothing of the response is written, and the worker goes back to the pool as soon as it returns. No thread is started:

```echo
$app->get('/ws', function(Request $req) : Response {
    return Response(handoff: function(Handoff $h) : void {
        tcp::Link $link = guard $h->take() else {
            return;
        }

        // your own loop, captured: it gets the link, early, and the rest of $h
        $loop->adopt($link, $h);
    });
});
```

`take()` answers the connection as a `tcp::Link`, once, plain or TLS alike. From then on it is yours: it has left the reactor, it no longer counts toward `maxConnections`, and libhttp never reads, writes, or closes it. Its try calls never block: watch it with a `tcp::Poller` (`add(link:)`), for what `needs` says, and read until null before you wait, because a TLS link can hold bytes no poller reports. What you wrote is out once `tryFlush` answers true. A callback that returns without calling `take()` leaves the connection to libhttp, which closes it with the lingering close any last response gets. Call `take()` inside the callback: afterwards it answers null.

What the handoff knows, all read-only:

- **`early`**: bytes already read past this request. After an upgrade request, the client's first bytes of the new protocol. On a kept connection, the next pipelined request. Use them before anything off the socket.
- **`keep`**: whether the connection may stay open after this response. The decision libhttp makes for its own: the client asked (HTTP/1.1 unless `Connection: close`, HTTP/1.0 only with `Connection: keep-alive`), `maxRequests` is not reached, and the server is not stopping.
- **`headers`**: the response's headers after every middleware ran, so a layer that adds `X-Request-Id` or a CORS header reaches what you write.
- **`method`**, **`version`**, **`peer`**, **`served`** (requests already answered on this connection before this one), and **`idle`** (`idleTimeout` in seconds).

When you answered the request and the connection may be kept, give it back:

```echo
$h->resume($rest);
```

`resume` works from any thread, and takes no lock, so resumes from many loop threads never queue on each other. Take the link out of your own poller first, and flush it. libhttp counts it again and parks it on the reactor it came from, as if a worker had just written a kept response. `$rest` is whatever you read past the end of your exchange, `early` you never used included. It is read before the socket, so a whole request in it is served right away. A connection that may not be kept (`keep` is false, so the head you wrote said `Connection: close`) gets the lingering close instead, and once the server is stopping every resume closes the connection. Either way it is libhttp's again. Only one `resume` counts, and only after a `take`. A field of the handoff cannot be passed straight to its own `resume`; copy it into a local first.

`stop()` does not wait for taken connections: they are yours, not the server's. A `resume` that comes after the stop closes the connection. `Response::hands()` says whether a response is a handoff, for a middleware that meters what it passes.

### Writing the head yourself

The taker writes the response, so libhttp exports how it writes its own, and the bytes match exactly:

```echo
string $out = $h->head(200, $headers, $length);    // the head for this request
string $piece = chunk($bytes);                      // one chunk of a chunked body
string $end = lastChunk();                          // 0, CRLF, CRLF
```

`head` is the status line with libhttp's reason phrase, your headers minus the framing ones (`Content-Length`, `Transfer-Encoding`, `Connection`, `Keep-Alive`) and any a CR, LF, or NUL would break, a `Date` unless you set one, then the framing and `Connection`. A `$length` of 0 or more is `Content-Length`. -1 is a body whose length you do not know: chunked over HTTP/1.1, and over HTTP/1.0 a body that ends at the close, so that head says `Connection: close` and you close after it. `Handoff::head` fills in `keep`, `version` and `idle` and knows a HEAD has no body to frame. Outside a handoff, `head($status, $headers, $length, $keep, $version, $idleSecs)` is the same function with everything spelled out. `chunk('')` is empty, never the last chunk by accident.

## Headers and query

**An `array` with a linear scan. Not a `map<string, string>`.** A map would compile. It would also hash exact bytes (so case-insensitive lookup would allocate a lowercase key on every insert *and* every read), drop every `Set-Cookie` after the first, and `get` would assert on a miss, which is gone in a release build.

`str::iequals` is the comparison HTTP actually wants. Repeats are kept. Order is arrival order.

```echo
echo $req->header('Content-Type') ?? '(none)';
array<string> $cookies = $req->headers->all('cookie');
```

`Query` is the same shape for `a=1&b=2`. `+` is a space, then `%XX` is a byte. A `%` that is not two hex digits is kept as written, which is the forgiving reading every browser takes.

## Threads

`listen` runs two kinds of thread. Reactors own every connection that is idle or still sending its request, and wait on all of them at once (libtcp's `Poller`: kqueue on darwin, epoll on linux, wepoll on Windows). The calling thread becomes the first reactor, and the rest get threads of their own. They all accept from the one listen socket, and a connection stays on the reactor that accepted it. On linux a new connection wakes one waiting reactor (`EPOLLEXCLUSIVE`), not all of them; kqueue and wepoll have no such flag, so on darwin and Windows every reactor hears of it and the ones that lose the race to accept move on. Once a request is complete, it goes into one queue that every worker takes from, so any free worker answers any reactor's request. The pool's default size is `thread::concurrency()`, at least one. There is one reactor per four workers by default, never more reactors than workers.

```echo
$app->workers(4);
$app->reactors(2);                         // default one per four workers
$app->maxBody(1024 * 1024);                // default 1 MiB
$app->headerTimeout(.secs(10));            // default 10 seconds
$app->bodyTimeout(.secs(60));              // default 60 seconds
$app->idleTimeout(.secs(5));               // default 5 seconds
$app->maxRequests(1000);                   // default 1000 per connection
$app->maxConnections(1024);                // default 1024
$app->backlog(4096);                       // default 4096, at least 1
$app->maxQueueWait(.secs(1));              // default 1 second
$app->maxMessage(1024 * 1024);             // websockets, default 1 MiB
$app->pingInterval(.secs(30));             // websockets, default 30 seconds
```

That split is the point. A worker only ever sees a whole request, and gives the connection back the moment its response is written. A browser tab holding a kept connection, or a client sending its headers a byte at a time, costs the reactor a slot and costs no worker anything. So `workers` bounds how many handlers run at once, not how many clients can be connected. The things that do hold a worker are a handler running, a stream writing, a websocket hook running, and a handoff callback running.

Writing a response does not hold a worker for a slow client either. A buffered response goes out with a non-blocking send; if the client has not made room within a millisecond, the worker hands the rest to the connection's reactor and goes back to the pool. The reactor writes as the socket has room, and only then reads the next request, so pipelined answers keep their order, and the connection is kept or closed just as the worker would have. A client that takes nothing for 10 seconds is closed, the send timeout a worker's write has. The reactor holds at most 4 MiB of one response (the worker writes anything above that itself first, blocking) and 256 MiB across all of them; past that a worker writes as it always did. A file is handed over the same way, by its offset, and sent with `sendfile`, or read and encrypted over TLS. An open websocket between messages holds nothing but its slot. A tunnel holds a thread of its own and its connection slot, never a worker. A taken handoff holds nothing of the server's at all.

A `Content-Length` above `maxBody` is 413 without reading the rest.

Each timeout is one deadline for the whole phase, not a per-read allowance. A client that sends one byte every few seconds still runs out at 10 seconds and gets a 408. The header clock starts at the first byte. Before that the connection is idle, and `idleTimeout` closes it without an answer, the same as a kept connection between requests. A request in progress (its head or body arriving) and a lingering close are checked every 100 ms, so their deadline can fire up to that much late. An idle connection, a websocket's ping and close clocks, and an event stream's heartbeat are checked on a slower tick, a fifth of the shortest of `idleTimeout`, `pingInterval` and `beatInterval`, between 100 ms and one second, so a reactor holding many idle connections does not walk all of them ten times a second; with the defaults an idle connection closes up to a second after its 5 seconds. Each send to a slow reader is capped at 10 seconds too.

Complete requests wait in a queue until a worker is free. A new connection is answered `503 Service Unavailable` with `Retry-After: 1`, straight from the reactor, once the oldest waiting request has waited `maxQueueWait`, or `maxConnections` connections are open. It is the wait that counts, not the length: one read of a busy reactor can queue hundreds of requests that workers take within microseconds, and that is not a server falling behind. A flood costs a refusal instead of a longer and longer line. Every connection is a file descriptor, so keep `maxConnections` under the process's `ulimit -n`. If the process runs out anyway, the server stops accepting for a moment instead of spinning on it. `backlog` is how many connections the kernel may hold on the listen socket before a reactor accepts them; past it the kernel makes a client's connect wait or refuses it, before libhttp sees anything. The kernel caps it at its own limit (`somaxconn`) without saying so.

A connection the server closes after answering gets a lingering close: the server shuts its side, drains what the client is still sending for up to two seconds or 4 MiB, then closes. That is what lets a client mid-upload read its 413 instead of a reset. The worker only shuts the write side. The reactor does the draining as bytes arrive, so a client that reads its answer and never hangs up costs a slot for two seconds, not a worker. The same goes for a websocket after its close. The 503 is the exception. It is a plain close, sent before the connection ever had a slot. Over TLS there is only the close.

`stop()` is safe from another thread. Every reactor wakes, closes its idle connections, and stops accepting. Requests already on a worker finish, and their connections close after the response. A buffered response a reactor was finishing for a slow client goes back to a worker to finish, blocking; a file a slow client was still taking is cut short, as a stream is. Open tunnels are closed, and their callbacks return. Connections a handoff took are not the server's and are not waited for. Then `listen` returns the bound port, and `port()` is 0 again. A `stop()` that comes while no `listen` is running, including one still starting up on another thread, is kept: the next `listen` binds and returns at once. A stopped server can `listen` again. `workers(0)` fails with `Error::tooFewWorkers` before bind.

A handler that `die`s ends the process, not just its worker. So does a failed `assert`, a `guard` with no `else`, or an index past the end of an array. Echo has no catch, and a `crash::` hook can report but not recover. There is no half-alive pool to repair. When a request is bad, return an error `Response` instead of stopping, and run a production server under something that restarts it: systemd's `Restart=`, launchd's `KeepAlive`, or your container runtime.

## Failures

`listen` answers `result<int32, Error>`. The value is the bound port. Bind failing is the thing you `guard`:

```echo
int32 $port = guard $app->listen('127.0.0.1', 8080) else ($e) {
    match ($e) {
        .bind($m) => {
            die("could not bind: {$m}");
        },
        .badPort => {
            die('port must be 0..65535');
        },
        else => {
            die("{$e}");
        },
    }
}
```

`Error` is an enum. `"{$e}"` is the sentence. A malformed *client* request is not this type: it is a 400 on that connection.

## Testing

```bash
echoc test                        # everything
echoc test --filter group:unit    # no network
echoc test --filter group:net     # loopback only
echoc test --define tls            # everything again, over TLS
```

The unit tests need no network at all. Parsing, routing, percent-decoding, and response rendering are pure Echo. The net tests bind `127.0.0.1:0`, send a request over a real socket, and `stop()`.

## Examples

```bash
echoc run -m . examples/hello.eco     # GET / on 127.0.0.1:8080
echoc run -m . examples/rest.eco      # /users/{id:number}, /posts/{page?}, POST /echo, a catch-all
echoc run -m . examples/stream.eco    # a request log, /events, /count, /readme
echoc run -m . examples/chat.eco      # a websocket chat room, open / in two tabs
cd examples/https && epm install && echoc run   # HTTPS, wss, and the redirect from plain HTTP
```

## What is not here yet

- **Several certificates on one port, and client certificates.** One `secure`, one certificate, which may carry many names. Getting it (ACME) is certbot's job, or your proxy's.
- **HTTP/2.** HTTP/1.1 and websockets. `Upgrade: h2c` is not answered, unless a handler passes it through as a tunnel.
- **Websocket extensions.** No `permessage-deflate`, and a message arrives whole, never as a stream of fragments.
- **Transfer codings other than chunked.** A `gzip` upload is 501, and responses are never compressed.
- **A static file server, cookies, multipart.** `Response(file:)` serves one file you named. Mapping a URL onto a directory, safely, is not in here. A JSON body is a string. libjson is how it becomes a value.
- **A Range header parser.** `Response(file:, offset:, length:)` is the slice, and a 416 when it does not fit. Reading `Range` off the request and picking 206 is the handler's job. A download that breaks starts over unless you do that.
- **A body cap the server enforces on the response.** Requests have `maxBody`. What you write back is yours.
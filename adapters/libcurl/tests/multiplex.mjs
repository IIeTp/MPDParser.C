import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { once } from 'node:events';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { createSecureServer } from 'node:http2';
import { createServer } from 'node:https';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { promisify } from 'node:util';

const exec = promisify(execFile);
const client = process.argv[2];
const dir = await mkdtemp(join(tmpdir(), 'mpd-curl-'));
const ca = join(dir, 'loopback.crt');
const key = join(dir, 'loopback.key');

async function check(tls, h2, separate, policy = 'multiplex') {
    const servers = [];
    async function listen() {
        const server = h2 ? createSecureServer({ ...tls, allowHTTP1: true }) : createServer(tls);
        servers.push(server);
        server.listen(0, '127.0.0.1');
        await once(server, 'listening');
        return 'https://127.0.0.1:' + server.address().port;
    }

    try {
        const origin = await listen();
        const master = separate ? await listen() : origin;
        let root;
        const connections = new Set();
        const streams = new Set();
        const children = [];
        const pending = [];
        const variants = Array.from({ length: 6 }, (_, i) =>
            `#EXT-X-STREAM-INF:BANDWIDTH=${1000 + i}\n${origin}/child-${i}.m3u8\n`);
        function respond(req, res) {
            assert.equal(req.httpVersion, h2 ? '2.0' : '1.1');
            const connection = h2 ? req.stream.session : req.socket;
            if (req.url === '/master.m3u8') {
                assert.equal(root, undefined);
                root = connection;
                res.end('#EXTM3U\n' + variants.join(''));
                return;
            }
            connections.add(connection);
            if (h2) streams.add(req.stream.id);
            const [, index] = /^\/child-(\d)\.m3u8$/.exec(req.url);
            children.push(Number(index));
            pending.push({ res, index });
            // Require four simultaneous requests. Release replies in reverse order.
            if (children.length === 4 || children.length === 6) {
                for (const { res, index } of pending.reverse()) {
                    res.statusCode = index === '2' ? 404 : 200;
                    res.end(`#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\nsegment-${index}.ts\n#EXT-X-ENDLIST\n`);
                }
                pending.length = 0;
            }
        }
        for (const server of servers) server.on('request', respond);
        await exec(client, [ca, master + '/master.m3u8', origin, policy], { timeout: 10000 });
        console.log(policy, h2 ? 'HTTP/2' : 'HTTP/1.1', separate ? 'new origin' : 'same origin',
            'child connections', connections.size, 'stream IDs', streams.size);
        assert.deepEqual(children.sort(), [0, 1, 2, 3, 4, 5]);
        assert.equal(connections.size, h2 ? 1 : 4);
        if (h2) {
            assert.equal(connections.has(root), !separate);
            assert.equal(streams.size, 6);
        }
    } finally {
        for (const server of servers) server.close();
    }
}

async function checkPeers(tls) {
    const replies = new Map();
    const sessions = new Set();
    const server = createSecureServer(tls, (req, res) => {
        sessions.add(req.stream.session);
        assert(!replies.has(req.url));
        replies.set(req.url, res);
        if (replies.size === 2) {
            replies.get('/b').end('/b');
            replies.get('/a').end('/a');
        } else if (replies.size === 4) {
            // Leave /cancel in flight until its owner closes the slot.
            replies.get('/keep').end('/keep');
        } else if (replies.size > 4) {
            res.end(req.url === '/oversize' ? 'x'.repeat(65) : req.url);
        }
    });
    try {
        server.listen(0, '127.0.0.1');
        await once(server, 'listening');
        await exec(client, [ca, 'https://127.0.0.1:' + server.address().port], { timeout: 10000 });
        assert.deepEqual([...replies.keys()].sort(), ['/a', '/again', '/b', '/cancel', '/keep', '/oversize']);
        assert.equal(sessions.size, 1);
        console.log('HTTP/2 shared loaders, cancellation and size limit passed');
    } finally {
        server.close();
    }
}

try {
    await exec('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
        '-subj', '/CN=127.0.0.1', '-addext', 'subjectAltName=IP:127.0.0.1', '-keyout', key, '-out', ca]);
    const tls = { key: await readFile(key), cert: await readFile(ca) };
    await check(tls, true, false);
    await check(tls, false, false);
    await check(tls, true, true);
    await check(tls, false, true);
    await check(tls, true, false, 'default');
    await check(tls, false, true, 'default');
    await checkPeers(tls);
} finally {
    await rm(dir, { recursive: true, force: true });
}

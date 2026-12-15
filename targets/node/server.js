'use strict';
// Node net server for netbench. The cluster primary forks NETBENCH_WORKERS
// workers and serves no connection itself; the variant chooses how
// connections reach the workers: rr, the primary accepts them and hands them
// out in turn, or shared, each worker accepts from the shared listening socket.
const cluster = require('node:cluster');
const net = require('node:net');

const HDR_LEN = 16;
const MAGIC = 0x4e455442;
const MAX_PAYLOAD = 65536;
const MAX_MESSAGE = HDR_LEN + MAX_PAYLOAD;

function fail(message) {
  process.stderr.write(`server.js: ${message}\n`);
  process.exit(2);
}

// Return the integer environment variable name, from 1 to max, or fallback.
function bounded(name, fallback, max) {
  const value = process.env[name];
  if (value === undefined || value === '') {
    if (fallback === undefined) fail(`${name} is not set`);
    return fallback;
  }
  if (!/^[0-9]{1,10}$/.test(value) || Number(value) < 1 || Number(value) > max)
    fail(`${name} must be an integer from 1 to ${max}`);
  return Number(value);
}

function primary() {
  const variant = process.argv[2];
  if (variant === 'rr') cluster.schedulingPolicy = cluster.SCHED_RR;
  else if (variant === 'shared') cluster.schedulingPolicy = cluster.SCHED_NONE;
  else fail(`unknown variant '${variant}'`);
  const count = bounded('NETBENCH_WORKERS', 1, 1024);
  bounded('NETBENCH_PORT', undefined, 65535);
  bounded('NETBENCH_RECV_SIZE', 16384, 1073741824);

  const workers = [];
  const stats = new Array(count).fill(null);
  let stopping = false;
  let exited = 0;
  let status = 0;

  function finish() {
    if (process.env.NETBENCH_STATS === '1') {
      const total = { connections: 0, messages: 0, bytes_in: 0, bytes_out: 0 };
      const perWorker = stats.map((s) => {
        s = s || { connections: 0, messages: 0, bytes_in: 0, bytes_out: 0,
          closed: 0 };
        total.connections += s.connections;
        total.messages += s.messages;
        total.bytes_in += s.bytes_in;
        total.bytes_out += s.bytes_out;
        // Connections reach a worker without a queue, so each one it
        // accepts counts as both queued and taken.
        return { enqueued: s.connections, dequeued: s.connections,
          closed: s.closed, messages: s.messages };
      });
      // Exit once the line is written: stderr may be an asynchronous pipe.
      process.stderr.write(JSON.stringify({ netbench_stats: 1, ...total,
        workers: perWorker }) + '\n', () => process.exit(status));
      return;
    }
    process.exit(status);
  }

  function stop() {
    if (stopping) return;
    stopping = true;
    for (const worker of workers) {
      if (worker.isConnected()) worker.send({ type: 'stop' }, () => {});
    }
    // A worker that does not stop in time is killed, so that the server
    // exits within the five seconds the runner allows.
    setTimeout(() => {
      for (const worker of workers) {
        if (worker.process.exitCode === null &&
            worker.process.signalCode === null) {
          status = 1;
          worker.process.kill('SIGKILL');
        }
      }
    }, 4000).unref();
  }

  for (let i = 0; i < count; i++) {
    const worker = cluster.fork({ NETBENCH_WORKER_INDEX: String(i) });
    workers.push(worker);
    worker.on('message', (msg) => {
      if (msg && msg.type === 'stats') stats[i] = msg.stats;
    });
    // A worker that cannot be started means the server cannot run with
    // NETBENCH_WORKERS workers.
    worker.on('error', (err) => {
      process.stderr.write(`server.js: worker ${i}: ${err.message}\n`);
      if (!stopping) status = 2;
      stop();
    });
    // close, unlike exit, follows the delivery of the worker's statistics.
    worker.process.on('close', (code, signal) => {
      if (!stopping) {
        process.stderr.write(`server.js: worker ${i} exited (${signal || code})\n`);
        status = 1;
        stop();
      } else if (code !== 0) {
        if (status === 0) status = 1;
      }
      if (++exited === count) finish();
    });
  }
  process.on('SIGTERM', stop);
  process.on('SIGINT', stop);
}

function worker() {
  const port = bounded('NETBENCH_PORT', undefined, 65535);
  const host = process.env.NETBENCH_HOST || '127.0.0.1';
  // One read never needs more than one largest message.
  const recvSize = Math.min(bounded('NETBENCH_RECV_SIZE', 16384, 1073741824),
    MAX_MESSAGE);
  const stats = { connections: 0, messages: 0, bytes_in: 0, bytes_out: 0,
    closed: 0 };
  const open = new Set();
  let stopping = false;

  // The primary stops the workers; signals sent to the whole process group
  // must not stop one before it reports.
  process.on('SIGTERM', () => {});
  process.on('SIGINT', () => {});

  function serve(accepted) {
    // net.Server reads accepted sockets into 64 KiB buffers and takes no
    // onread option. Take the handle before the socket starts reading and
    // wrap it the way net.Server does, reading straight into pending with at
    // most wanted bytes a read.
    const handle = accepted._handle;
    accepted._handle = null;
    stats.connections++;

    // Bytes read but not yet handled. There is room for an unfinished message
    // and one more read after it, so that the unfinished message is moved to
    // the front only when the space after it is too small for a read, not
    // before every read. A read takes at most recvSize bytes, and never more
    // than one largest message.
    const wanted = Math.min(recvSize, MAX_MESSAGE);
    const pending = Buffer.allocUnsafe(2 * MAX_MESSAGE);
    let start = 0;
    let end = 0;
    // writing: a response is still queued; stalled: reading was stopped.
    let writing = false;
    let stalled = false;
    let socket = null;

    // Handle the complete messages in pending, one at a time. Return false
    // when a response is still being written: the rest waits for it.
    function handle_messages() {
      while (end - start >= HDR_LEN) {
        if (pending.readUInt32BE(start) !== MAGIC) {
          socket.destroy();
          return false;
        }
        const len = pending.readUInt32BE(start + 4);
        if (len > MAX_PAYLOAD) {
          socket.destroy();
          return false;
        }
        const size = HDR_LEN + len;
        if (end - start < size) break;

        // The response is the message itself: write it from pending with one
        // call, and leave pending alone until the write completes.
        const at = start;
        start += size;
        stats.messages++;
        stats.bytes_out += size;
        let waiting = false;
        socket.write(pending.subarray(at, at + size), (err) => {
          // The callback also runs, later, for a write that completed at
          // once; only one that left bytes queued holds the rest back.
          if (!waiting) return;
          writing = false;
          if (err || socket.destroyed) return;
          if (handle_messages() && stalled) {
            stalled = false;
            // The next read's buffer was taken when reading stopped, and the
            // bytes not yet handled may have moved since: point it after them.
            socket._handle.useUserBuffer(pending.subarray(end, end + wanted));
            socket.resume();
          }
        });
        // A write that failed at once has destroyed the socket.
        if (socket.destroyed) return false;
        if (socket.writableLength > 0) {
          waiting = true;
          writing = true;
          return false;
        }
      }
      if (start === end) {
        start = end = 0;
      } else if (pending.length - end < wanted) {
        // The unfinished message is shorter than one largest message, so
        // after the move the read and the rest of the message fit.
        pending.copy(pending, 0, start, end);
        end -= start;
        start = 0;
      }
      return true;
    }

    socket = new net.Socket({
      handle,
      readable: true,
      writable: true,
      onread: {
        // Each read goes straight into pending, after the bytes not yet
        // handled; handle_messages leaves room for it.
        buffer: () => pending.subarray(end, end + wanted),
        // Returning false pauses reading until the response is written.
        callback(nread) {
          stats.bytes_in += nread;
          end += nread;
          if (writing || !handle_messages()) {
            stalled = true;
            return false;
          }
          return true;
        },
      },
    });
    open.add(socket);
    socket.on('error', () => {});
    socket.on('close', () => {
      // Let net.Server count the connection as closed.
      accepted.destroy();
      open.delete(socket);
      if (!stopping) stats.closed++;
    });
  }

  const server = net.createServer({ pauseOnConnect: true, noDelay: true }, serve);
  server.on('error', (err) => {
    process.stderr.write(`server.js: ${err.message}\n`);
    process.exit(1);
  });
  server.listen({ host, port });

  process.on('message', (msg) => {
    if (!msg || msg.type !== 'stop' || stopping) return;
    stopping = true;
    server.close();
    for (const socket of open) socket.destroy();
    process.send({ type: 'stats', stats }, () => process.exit(0));
  });
}

if (cluster.isPrimary) primary();
else worker();

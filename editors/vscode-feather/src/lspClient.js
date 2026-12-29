'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { spawn } = require('node:child_process');

function resolveCompilerExecutable(workspacePath, configured, existsSync = fs.existsSync, platform = process.platform) {
  const value = typeof configured === 'string' ? configured.trim() : '';
  if (value) {
    if (path.isAbsolute(value) || !workspacePath) return value;
    if (!/[\\/]/.test(value)) return value;
    return path.resolve(workspacePath, value);
  }
  const exe = platform === 'win32' ? 'featherc.exe' : 'featherc';
  if (workspacePath) {
    for (const sub of ['release', 'debug', 'custom-syntax']) {
      const candidate = path.join(workspacePath, 'build', sub, exe);
      if (existsSync(candidate)) return candidate;
    }
  }
  return 'featherc';
}

class FeatherLspClient {
  constructor(options = {}) {
    this.executable = options.executable || 'featherc';
    this.modulePath = options.modulePath || '';
    this.rootUri = options.rootUri || null;
    this.onDiagnostics = options.onDiagnostics || (() => {});
    this.onError = options.onError || (() => {});
    this.spawnImpl = options.spawn || spawn;
    this.proc = null;
    this.nextId = 1;
    this.pending = new Map();
    this.buffer = Buffer.alloc(0);
    this.readyPromise = null;
    this.disposed = false;
  }

  start() {
    if (this.readyPromise) return this.readyPromise;
    const args = ['--lsp'];
    if (this.modulePath) args.push('--module-path', this.modulePath);
    this.proc = this.spawnImpl(this.executable, args, { stdio: ['pipe', 'pipe', 'pipe'] });
    this.proc.stdout.on('data', chunk => this._onData(chunk));
    this.proc.on('error', err => {
      this._rejectAll(err);
      this.onError(err);
    });
    this.proc.on('exit', () => {
      this._rejectAll(new Error('featherc --lsp exited'));
      this.proc = null;
      this.readyPromise = null;
    });

    this.readyPromise = this.request('initialize', {
      processId: process.pid,
      rootUri: this.rootUri,
      initializationOptions: this.modulePath ? { modulePath: this.modulePath } : {},
      capabilities: {}
    }).then(result => {
      this.notify('initialized', {});
      return result;
    });
    return this.readyPromise;
  }

  _rejectAll(err) {
    for (const [, entry] of this.pending) entry.reject(err);
    this.pending.clear();
  }

  _send(payload) {
    if (!this.proc || !this.proc.stdin || this.proc.stdin.destroyed) return;
    const body = Buffer.from(JSON.stringify(payload), 'utf8');
    const header = Buffer.from(`Content-Length: ${body.length}\r\n\r\n`, 'ascii');
    this.proc.stdin.write(Buffer.concat([header, body]));
  }

  request(method, params) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this._send({ jsonrpc: '2.0', id, method, params });
    });
  }

  notify(method, params) {
    this._send({ jsonrpc: '2.0', method, params });
  }

  _onData(chunk) {
    this.buffer = Buffer.concat([this.buffer, chunk]);
    while (true) {
      const sep = this.buffer.indexOf('\r\n\r\n');
      if (sep === -1) return;
      const header = this.buffer.subarray(0, sep).toString('ascii');
      const match = /Content-Length:\s*(\d+)/i.exec(header);
      if (!match) {
        this.buffer = this.buffer.subarray(sep + 4);
        continue;
      }
      const length = Number(match[1]);
      const end = sep + 4 + length;
      if (this.buffer.length < end) return;
      const raw = this.buffer.subarray(sep + 4, end).toString('utf8');
      this.buffer = this.buffer.subarray(end);
      let msg;
      try {
        msg = JSON.parse(raw);
      } catch {
        continue;
      }
      this._handleMessage(msg);
    }
  }

  _handleMessage(msg) {
    if (msg.id !== undefined && this.pending.has(msg.id)) {
      const { resolve, reject } = this.pending.get(msg.id);
      this.pending.delete(msg.id);
      if (msg.error) reject(new Error(msg.error.message || 'LSP error'));
      else resolve(msg.result);
      return;
    }
    if (msg.method === 'textDocument/publishDiagnostics' && msg.params) {
      this.onDiagnostics(msg.params.uri, msg.params.diagnostics || []);
    }
  }

  async dispose() {
    if (this.disposed) return;
    this.disposed = true;
    if (!this.proc) return;
    try {
      await this.request('shutdown', null);
      this.notify('exit', null);
    } catch {
      // ignore
    }
    if (this.proc) {
      this.proc.kill();
      this.proc = null;
    }
  }
}

module.exports = { FeatherLspClient, resolveCompilerExecutable };

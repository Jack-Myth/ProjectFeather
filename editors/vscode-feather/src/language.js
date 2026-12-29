'use strict';

const { FeatherLspClient, resolveCompilerExecutable } = require('./lspClient');

const TOKEN_TYPES = ['keyword', 'type', 'function', 'variable', 'property', 'string', 'number', 'comment', 'operator'];

function lspRangeToVsCode(vscode, range) {
  return new vscode.Range(
    new vscode.Position(range.start.line, range.start.character),
    new vscode.Position(range.end.line, range.end.character)
  );
}

function mapCompletionKind(vscode, kind) {
  const k = vscode.CompletionItemKind;
  switch (kind) {
    case 2: return k.Method;
    case 3: return k.Function;
    case 5: return k.Field;
    case 6: return k.Variable;
    case 7: return k.Class;
    case 8: return k.Interface;
    case 9: return k.Module;
    case 13: return k.Enum;
    case 14: return k.Keyword;
    case 25: return k.TypeParameter;
    default: return k.Variable;
  }
}

function registerLanguage(vscode, context) {
  const diagnostics = vscode.languages.createDiagnosticCollection('feather');
  const folder = vscode.workspace.workspaceFolders && vscode.workspace.workspaceFolders[0];
  const workspacePath = folder ? folder.uri.fsPath : '';
  const cfg = vscode.workspace.getConfiguration('feather');
  const executable = resolveCompilerExecutable(workspacePath, cfg.get('compilerExecutable', 'featherc'));
  const modulePath = cfg.get('modulePath') || '';

  const client = new FeatherLspClient({
    executable,
    modulePath,
    rootUri: folder ? folder.uri.toString() : null,
    onDiagnostics(uriStr, items) {
      const uri = vscode.Uri.parse(uriStr);
      const list = items.map(d => {
        const diag = new vscode.Diagnostic(lspRangeToVsCode(vscode, d.range), d.message, vscode.DiagnosticSeverity.Error);
        diag.source = d.source || 'featherc';
        return diag;
      });
      diagnostics.set(uri, list);
    }
  });

  const opened = new Set();
  async function ensureOpen(doc) {
    if (doc.languageId !== 'feather') return false;
    await client.start();
    const uri = doc.uri.toString();
    if (!opened.has(uri)) {
      opened.add(uri);
      client.notify('textDocument/didOpen', {
        textDocument: { uri, languageId: 'feather', version: doc.version, text: doc.getText() }
      });
    }
    return true;
  }

  for (const doc of vscode.workspace.textDocuments || []) {
    if (doc.languageId === 'feather') ensureOpen(doc).catch(() => {});
  }

  const legend = new vscode.SemanticTokensLegend(TOKEN_TYPES, []);

  context.subscriptions.push(
    diagnostics,
    { dispose: () => { client.dispose(); } },
    vscode.workspace.onDidOpenTextDocument(doc => {
      if (doc.languageId === 'feather') ensureOpen(doc).catch(() => {});
    }),
    vscode.workspace.onDidChangeTextDocument(event => {
      const doc = event.document;
      if (doc.languageId !== 'feather') return;
      client.start().then(() => {
        const uri = doc.uri.toString();
        if (!opened.has(uri)) {
          opened.add(uri);
          client.notify('textDocument/didOpen', {
            textDocument: { uri, languageId: 'feather', version: doc.version, text: doc.getText() }
          });
        } else {
          client.notify('textDocument/didChange', {
            textDocument: { uri, version: doc.version },
            contentChanges: [{ text: doc.getText() }]
          });
        }
      }).catch(() => {});
    }),
    vscode.workspace.onDidCloseTextDocument(doc => {
      if (doc.languageId !== 'feather') return;
      const uri = doc.uri.toString();
      opened.delete(uri);
      diagnostics.delete(doc.uri);
      if (client.proc) client.notify('textDocument/didClose', { textDocument: { uri } });
    }),
    vscode.languages.registerDocumentSemanticTokensProvider('feather', {
      async provideDocumentSemanticTokens(doc) {
        if (!(await ensureOpen(doc))) return null;
        const res = await client.request('textDocument/semanticTokens/full', {
          textDocument: { uri: doc.uri.toString() }
        });
        const data = (res && Array.isArray(res.data)) ? new Uint32Array(res.data) : new Uint32Array(0);
        return new vscode.SemanticTokens(data);
      }
    }, legend),
    vscode.languages.registerCompletionItemProvider('feather', {
      async provideCompletionItems(doc, pos) {
        if (!(await ensureOpen(doc))) return [];
        const items = await client.request('textDocument/completion', {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character }
        });
        if (!Array.isArray(items)) return [];
        return items.map(it => {
          const item = new vscode.CompletionItem(it.label, mapCompletionKind(vscode, it.kind));
          if (it.detail) item.detail = it.detail;
          return item;
        });
      }
    }, '.'),
    vscode.languages.registerDefinitionProvider('feather', {
      async provideDefinition(doc, pos) {
        if (!(await ensureOpen(doc))) return null;
        const loc = await client.request('textDocument/definition', {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character }
        });
        if (!loc || !loc.uri || !loc.range) return null;
        return new vscode.Location(vscode.Uri.parse(loc.uri), lspRangeToVsCode(vscode, loc.range));
      }
    }),
    vscode.languages.registerHoverProvider('feather', {
      async provideHover(doc, pos) {
        if (!(await ensureOpen(doc))) return null;
        const res = await client.request('textDocument/hover', {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character }
        });
        if (!res || !res.contents) return null;
        const md = typeof res.contents === 'string' ? res.contents : (res.contents.value || '');
        return md ? new vscode.Hover(new vscode.MarkdownString(md)) : null;
      }
    }),
    vscode.languages.registerSignatureHelpProvider('feather', {
      async provideSignatureHelp(doc, pos) {
        if (!(await ensureOpen(doc))) return null;
        const res = await client.request('textDocument/signatureHelp', {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character }
        });
        if (!res || !Array.isArray(res.signatures) || res.signatures.length === 0) return null;
        const help = new vscode.SignatureHelp();
        help.signatures = res.signatures.map(s => {
          const sig = new vscode.SignatureInformation(s.label);
          sig.parameters = (s.parameters || []).map(p => new vscode.ParameterInformation(p.label));
          return sig;
        });
        help.activeSignature = res.activeSignature || 0;
        help.activeParameter = res.activeParameter || 0;
        return help;
      }
    }, '(', ','),
    vscode.languages.registerInlayHintsProvider('feather', {
      async provideInlayHints(doc, range) {
        if (!(await ensureOpen(doc))) return [];
        const res = await client.request('textDocument/inlayHint', {
          textDocument: { uri: doc.uri.toString() },
          range: {
            start: { line: range.start.line, character: range.start.character },
            end: { line: range.end.line, character: range.end.character }
          }
        });
        if (!Array.isArray(res)) return [];
        return res.map(h => new vscode.InlayHint(
          new vscode.Position(h.position.line, h.position.character),
          h.label,
          vscode.InlayHintKind.Type
        ));
      }
    })
  );
  return client;
}

module.exports = { registerLanguage, TOKEN_TYPES };

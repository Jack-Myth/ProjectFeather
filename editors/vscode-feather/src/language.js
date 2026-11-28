'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { indexSource, insight } = require('./types');
const { KEYWORDS, BUILTINS, SNIPPETS } = require('./completion');

function registerLanguage(vscode, context) {
  const cache = new Map(), locations = new WeakMap();
  function indexed(key, version, source) {
    const hit = cache.get(key);
    if (hit?.version === version) return hit.module;
    const module = indexSource(source());
    locations.set(module, key);
    if (cache.size >= 128) cache.delete(cache.keys().next().value);
    cache.set(key, { version, module });
    return module;
  }
  const fileKey = file => process.platform === 'win32' ? path.normalize(file).toLowerCase() : file;
  function documentIndex(doc) {
    const key = doc.uri.scheme === 'file' ? fileKey(doc.uri.fsPath) : doc.uri.toString();
    return indexed(key, 'open:' + doc.version, () => doc.getText());
  }
  function load(from, spec) {
    let file;
    if (/^[A-Za-z_]\w*$/.test(spec)) {
      const uri = vscode.Uri?.file(locations.get(from));
      const workspace = uri && vscode.workspace.getWorkspaceFolder?.(uri)?.uri.fsPath;
      const configured = vscode.workspace.getConfiguration?.('feather', uri)?.get('modulePath');
      const executable = process.platform === 'win32' ? 'feather.exe' : 'feather';
      const directories = [];
      if (configured) directories.push(path.resolve(workspace || path.dirname(locations.get(from)), configured));
      if (workspace) for (const build of ['debug', 'release'])
        directories.push(path.join(workspace, 'build', build, 'modules'));
      for (const entry of (process.env.PATH || '').split(path.delimiter)) {
        if (entry && fs.existsSync(path.join(entry, executable))) directories.push(path.join(entry, 'modules'));
      }
      file = directories.map(dir => path.join(dir, spec + '.fdecl')).find(candidate => fs.existsSync(candidate));
      if (!file) return;
    } else {
      if (!/^\.{1,2}\//.test(spec) || !path.isAbsolute(locations.get(from))) return;
      file = path.resolve(path.dirname(locations.get(from)), spec);
    }
    if (!path.extname(file)) file += '.fe';
    if (!['.fe', '.fdecl'].includes(path.extname(file))) return;
    const key = fileKey(file);
    const doc = vscode.workspace.textDocuments.find(d => d.uri.scheme === 'file' && fileKey(d.uri.fsPath) === key);
    if (doc) return documentIndex(doc);
    try {
      const stat = fs.statSync(file);
      if (stat.isFile()) return indexed(key, 'disk:' + stat.mtimeMs + ':' + stat.size, () => fs.readFileSync(file, 'utf8'));
    } catch { /* An import may be incomplete while typing. */ }
  }
  function at(doc, pos) { return insight(documentIndex(doc), doc.offsetAt(pos), load); }
  const kinds = vscode.CompletionItemKind;
  const symbolKinds = {
    class: kinds.Class, interface: kinds.Interface, method: kinds.Method, field: kinds.Field,
    function: kinds.Function, parameter: kinds.Variable, variable: kinds.Variable, type: kinds.Keyword
  };
  function item(name, kind, detail) {
    const it = new vscode.CompletionItem(name, kind);
    it.detail = detail;
    return it;
  }
  context.subscriptions.push(
    vscode.workspace.onDidCloseTextDocument(doc => cache.delete(doc.uri.scheme === 'file' ? fileKey(doc.uri.fsPath) : doc.uri.toString())),
    vscode.languages.registerCompletionItemProvider('feather', {
      provideCompletionItems(doc, pos) {
        const info = at(doc, pos);
        if (info.hidden) return [];
        const { only, symbols } = info.complete();
        const result = symbols.map(s => item(s.name, symbolKinds[s.kind], info.label(s)));
        if (!only) {
          for (const [name, detail] of KEYWORDS) result.push(item(name, kinds.Keyword, detail));
          for (const [name, detail] of BUILTINS) result.push(item(name, kinds.Function, detail));
          for (const [name, text, detail] of SNIPPETS) {
            const it = item(name, kinds.Snippet, detail);
            it.insertText = new vscode.SnippetString(text);
            result.push(it);
          }
        }
        return result;
      }
    }, '.'),
    vscode.languages.registerDefinitionProvider('feather', {
      async provideDefinition(doc, pos) {
        const info = at(doc, pos);
        const s = !info.hidden && info.hover();
        if (!s?.token) return;
        const target = s.module === documentIndex(doc) ? doc :
          await vscode.workspace.openTextDocument(vscode.Uri.file(locations.get(s.module)));
        return new vscode.Location(target.uri, target.positionAt(s.token.start));
      }
    }),
    vscode.languages.registerHoverProvider('feather', {
      provideHover(doc, pos) {
        const info = at(doc, pos);
        if (info.hidden) return;
        const s = info.hover();
        if (s) return new vscode.Hover(new vscode.MarkdownString().appendCodeblock(info.label(s), 'feather'));
      }
    }),
    vscode.languages.registerSignatureHelpProvider('feather', {
      provideSignatureHelp(doc, pos) {
        const info = at(doc, pos);
        const call = !info.hidden && info.signature();
        if (!call) return;
        const sig = new vscode.SignatureInformation(info.label(call.fn));
        sig.parameters = call.fn.params.map(p => new vscode.ParameterInformation(p.label));
        const help = new vscode.SignatureHelp();
        help.signatures = [sig];
        help.activeSignature = 0;
        help.activeParameter = Math.min(call.active, Math.max(0, sig.parameters.length - 1));
        return help;
      }
    }, '(', ','),
    vscode.languages.registerInlayHintsProvider('feather', {
      provideInlayHints(doc, range) {
        const module = documentIndex(doc);
        const start = doc.offsetAt(range.start), end = doc.offsetAt(range.end);
        const info = insight(module, start, load), hints = [];
        for (const s of module.locals) {
          if (s.token.end < start || s.token.end > end) continue;
          const type = info.hint(s);
          if (type) hints.push(new vscode.InlayHint(doc.positionAt(s.token.end), ': ' + type, vscode.InlayHintKind.Type));
        }
        return hints;
      }
    })
  );
}

module.exports = { registerLanguage };

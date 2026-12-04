const vscode = require('vscode');
const { LanguageClient, TransportKind } = require('vscode-languageclient/node');
const path = require('path');
const fs = require('fs');
const { spawn } = require('child_process');

let client;
let outputChannel;
let statusBarItem;
let extensionContext;

function activate(context) {
    extensionContext = context;
    outputChannel = vscode.window.createOutputChannel('GlowLang');

    statusBarItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 100);
    statusBarItem.text = '$(flame) GlowLang';
    statusBarItem.tooltip = 'GlowLang is active';
    statusBarItem.command = 'glowlang.run';
    statusBarItem.show();
    context.subscriptions.push(statusBarItem);

    const config = vscode.workspace.getConfiguration('glowlang');
    if (config.get('enableLsp', true)) {
        startLspClient(context);
    }

    context.subscriptions.push(
        vscode.commands.registerCommand('glowlang.run', () => runCurrentSubcommand('run', 'GlowLang Run')),
        vscode.commands.registerCommand('glowlang.runWithArgs', () => runWithArguments()),
        vscode.commands.registerCommand('glowlang.debug', () => runCurrentSubcommand('debug', 'GlowLang Debug')),
        vscode.commands.registerCommand('glowlang.profile', () => runCurrentSubcommand('profile', 'GlowLang Profiler')),
        vscode.commands.registerCommand('glowlang.test', () => runTests()),
        vscode.commands.registerCommand('glowlang.format', () => vscode.commands.executeCommand('editor.action.formatDocument')),
        vscode.commands.registerCommand('glowlang.packageInit', () => runGduCommand(['init'])),
        vscode.commands.registerCommand('glowlang.packageInstall', () => runGduCommand(['install'])),
        vscode.commands.registerCommand('glowlang.restartLsp', () => restartLsp(context)),
        vscode.languages.registerDocumentFormattingEditProvider('glow', {
            provideDocumentFormattingEdits(document) {
                return formatGlowDocument(document);
            }
        })
    );

    outputChannel.appendLine('[GlowLang] Extension activated');
}

function firstExisting(candidates) {
    for (const c of candidates) {
        if (c && fs.existsSync(c)) return c;
    }
    return null;
}

function getGlowPath(context) {
    const config = vscode.workspace.getConfiguration('glowlang');
    const configured = (config.get('path') || '').trim();
    if (configured && configured !== 'glowlang') {
        return configured;
    }

    const names = process.platform === 'win32' ? ['glowlang.exe', 'glowlang'] : ['glowlang'];
    const candidates = [];
    const ws = vscode.workspace.workspaceFolders;
    if (ws && ws.length > 0) {
        const root = ws[0].uri.fsPath;
        for (const n of names) {
            candidates.push(path.join(root, 'bin', n));
            candidates.push(path.join(root, 'bin', 'Release', n));
        }
    }
    const ctx = context || extensionContext;
    if (ctx && ctx.extensionPath) {
        for (const n of names) {
            candidates.push(path.join(ctx.extensionPath, '..', '..', 'bin', n));
            candidates.push(path.join(ctx.extensionPath, '..', '..', 'bin', 'Release', n));
        }
    }
    return firstExisting(candidates) || 'glowlang';
}

function startLspClient(context) {
    const serverPath = getGlowPath(context);
    const serverOptions = {
        run:   { command: serverPath, args: ['--lsp'], transport: TransportKind.stdio },
        debug: { command: serverPath, args: ['--lsp'], transport: TransportKind.stdio }
    };

    const clientOptions = {
        documentSelector: [{ scheme: 'file', language: 'glow' }],
        synchronize: {
            fileEvents: vscode.workspace.createFileSystemWatcher('**/*.glow')
        },
        outputChannel: outputChannel,
        traceOutputChannel: outputChannel
    };

    client = new LanguageClient(
        'glowlangLsp',
        'GlowLang LSP Server',
        serverOptions,
        clientOptions
    );

    client.start().then(() => {
        outputChannel.appendLine(`[GlowLang] LSP server connected (${serverPath})`);
        statusBarItem.text = '$(flame) GlowLang LSP';
    }).catch(err => {
        outputChannel.appendLine(`[GlowLang] LSP failed to start (${serverPath}): ${err.message}`);
        statusBarItem.text = '$(flame) GlowLang (no LSP)';
    });
}

function runShellTask(label, exe, args, cwd) {
    const scope = (vscode.workspace.workspaceFolders && vscode.workspace.workspaceFolders[0]) || vscode.TaskScope.Global;
    const execOpts = cwd ? { cwd } : undefined;
    const execution = new vscode.ShellExecution(exe, args, execOpts);
    const task = new vscode.Task({ type: 'glowlang', file: args[1] || '' }, scope, label, 'GlowLang', execution);
    task.presentationOptions = { reveal: vscode.TaskRevealKind.Always, focus: true };
    return vscode.tasks.executeTask(task);
}

function runCurrentSubcommand(subcommand, label) {
    const editor = vscode.window.activeTextEditor;
    if (!editor || editor.document.languageId !== 'glow') {
        vscode.window.showWarningMessage('No active .glow file');
        return;
    }
    editor.document.save().then(() => {
        const filePath = editor.document.fileName;
        runShellTask(label, getGlowPath(), [subcommand, filePath], path.dirname(filePath));
    });
}

function runWithArguments() {
    const editor = vscode.window.activeTextEditor;
    if (!editor || editor.document.languageId !== 'glow') {
        vscode.window.showWarningMessage('No active .glow file');
        return;
    }
    vscode.window.showInputBox({
        prompt: 'Enter arguments for the GlowLang script',
        placeHolder: '--flag1 value1 --flag2 value2'
    }).then(raw => {
        if (raw === undefined) return;
        const extra = raw.trim() ? raw.trim().split(/\s+/) : [];
        editor.document.save().then(() => {
            const filePath = editor.document.fileName;
            runShellTask('GlowLang Run', getGlowPath(), ['run', filePath, ...extra], path.dirname(filePath));
        });
    });
}

function runTests() {
    const ws = vscode.workspace.workspaceFolders;
    const editor = vscode.window.activeTextEditor;
    const cwd = (ws && ws.length > 0) ? ws[0].uri.fsPath
              : (editor ? path.dirname(editor.document.fileName) : undefined);
    runShellTask('GlowLang Test', getGlowPath(), ['test'], cwd);
}

function formatGlowDocument(document) {
    return new Promise((resolve) => {
        const original = document.getText();
        if (!original.trim()) {
            resolve([]);
            return;
        }
        const child = spawn(getGlowPath(), ['fmt', '-'], {
            cwd: path.dirname(document.fileName || '') || undefined
        });
        const outChunks = [];
        const errChunks = [];
        let settled = false;
        const timer = setTimeout(() => {
            if (!settled) {
                settled = true;
                try { child.kill(); } catch (_) { /* ignore */ }
                resolve([]);
            }
        }, 10000);

        child.stdout.on('data', chunk => outChunks.push(chunk));
        child.stderr.on('data', chunk => errChunks.push(chunk));
        child.on('error', err => {
            clearTimeout(timer);
            if (!settled) {
                settled = true;
                outputChannel.appendLine(`[GlowLang] Format failed: ${err.message}`);
                resolve([]);
            }
        });
        child.on('close', code => {
            clearTimeout(timer);
            if (settled) return;
            settled = true;
            if (code !== 0) {
                const msg = Buffer.concat(errChunks).toString('utf8').trim();
                if (msg) outputChannel.appendLine(`[GlowLang] ${msg}`);
                resolve([]);
                return;
            }
            const formatted = Buffer.concat(outChunks).toString('utf8');
            if (!formatted || formatted === original) {
                resolve([]);
                return;
            }
            const fullRange = new vscode.Range(
                document.positionAt(0),
                document.positionAt(original.length)
            );
            resolve([vscode.TextEdit.replace(fullRange, formatted)]);
        });
        child.stdin.on('error', () => { /* child exited early */ });
        child.stdin.end(original, 'utf8');
    });
}

function getGduPath() {
    const glowPath = getGlowPath();
    const dir = path.dirname(glowPath);
    if (dir && dir !== '.') {
        const names = process.platform === 'win32' ? ['gdu.exe', 'gdu'] : ['gdu'];
        const found = firstExisting(names.map(n => path.join(dir, n)));
        if (found) return found;
    }
    return 'gdu';
}

function runGduCommand(args) {
    const ws = vscode.workspace.workspaceFolders;
    if (!ws || ws.length === 0) {
        vscode.window.showErrorMessage('No workspace folder open');
        return;
    }
    runShellTask('GlowLang Package Manager', getGduPath(), args, ws[0].uri.fsPath);
}

async function restartLsp(context) {
    if (client) {
        await client.stop();
        outputChannel.appendLine('[GlowLang] LSP server stopped');
    }
    startLspClient(context || extensionContext);
}

function deactivate() {
    if (statusBarItem) statusBarItem.dispose();
    if (outputChannel) outputChannel.dispose();
    if (!client) return undefined;
    return client.stop();
}

module.exports = {
    activate,
    deactivate
};

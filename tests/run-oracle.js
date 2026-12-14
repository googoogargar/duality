#!/usr/bin/env node
/*
 * Validate suite ground truth against the Node.js version in node_version.
 * Cases are executed with node:vm; expected stdout comes from <suite>/index.txt.
 *
 * Usage: tests/run-oracle.js [SUITE ...]   (all suites if omitted)
 */
'use strict';

const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const assert = require('node:assert/strict');

const TESTS_DIR = __dirname;
const SUITES_DIR = path.join(TESTS_DIR, 'suites');

function expectedVersion() {
    return fs.readFileSync(path.join(TESTS_DIR, 'node_version'), 'utf8')
        .trim().replace(/^v/, '');
}

function usage() {
    console.log(`Usage: ${path.basename(process.argv[1])} [SUITE ...]`);
    console.log('');
    console.log('Run each case with node:vm and compare stdout with index.txt.');
    console.log('SUITE defaults to every suite under tests/suites/.');
}

const args = process.argv.slice(2);
const selected = [];
for (const arg of args) {
    if (arg === '-h' || arg === '--help') {
        usage();
        process.exit(0);
    }
    if (arg.startsWith('-')) {
        console.error(`unknown option: ${arg}`);
        process.exit(2);
    }
    selected.push(arg);
}

function indexFile(suite) {
    return path.join(SUITES_DIR, suite, 'index.txt');
}

function listSuites() {
    return fs.readdirSync(SUITES_DIR, { withFileTypes: true })
        .filter(d => d.isDirectory() && fs.existsSync(indexFile(d.name)))
        .map(d => d.name);
}

function parseIndex(suite) {
    const file = indexFile(suite);
    const cases = [];
    const lines = fs.readFileSync(file, 'utf8').split(/\r?\n/);
    for (const line of lines) {
        if (!line.trim()) continue;
        const space = line.indexOf(' ');
        if (space <= 0) throw new Error(`bad line in ${file}: ${JSON.stringify(line)}`);
        cases.push({ name: line.slice(0, space), expected: line.slice(space + 1) });
    }
    return cases;
}

async function runCase(suite, name) {
    const source = fs.readFileSync(path.join(SUITES_DIR, suite, name), 'utf8');
    const sandbox = { console };
    vm.createContext(sandbox);
    vm.runInContext(source, sandbox, { filename: name, displayErrors: true });

    // Microtasks queued by the case (including chained .then callbacks) are
    // drained at the macrotask boundary, mirroring duality_drain_microtasks.
    await new Promise(resolve => setImmediate(resolve));
    return sandbox.result;
}

(async () => {
    const suites = selected.length ? selected : listSuites();
    for (const suite of suites) {
        if (!fs.existsSync(indexFile(suite))) {
            console.error(`no such test suite: ${suite}`);
            process.exit(2);
        }
    }
    if (!suites.length) {
        console.error(`no test suites found under ${SUITES_DIR}`);
        process.exit(2);
    }

    assert.strictEqual(
        process.version.replace(/^v/, ''),
        expectedVersion(),
        `node version does not match tests/node_version (running ${process.version})`
    );
    console.log(`oracle: node ${process.version}`);
    let failed = 0;

    for (const suite of suites) {
        console.log(`== suite: ${suite} ==`);
        const cases = parseIndex(suite);
        let passed = 0;
        for (const c of cases) {
            const file = path.join(SUITES_DIR, suite, c.name);
            if (!fs.existsSync(file)) {
                console.log(`FAIL ${c.name}: missing ${file}`);
                failed++;
                continue;
            }
            try {
                const actual = await runCase(suite, c.name);
                if (typeof actual === 'string' && actual === c.expected) {
                    console.log(`PASS ${c.name}`);
                    passed++;
                } else {
                    console.log(`FAIL ${c.name}`);
                    console.log(`  expected stdout=${JSON.stringify(c.expected)}`);
                    console.log(`  actual   stdout=${JSON.stringify(actual)}`);
                    failed++;
                }
            } catch (e) {
                console.log(`FAIL ${c.name}`);
                console.log(`  error: ${e && e.message ? e.message : String(e)}`);
                failed++;
            }
        }
        console.log(`summary ${suite}: ${passed}/${cases.length} passed`);
    }

    if (failed) {
        console.log(`${failed} case(s) failed`);
        process.exit(1);
    }
    console.log('ALL PASSED');
})().catch(e => {
    console.error(e);
    process.exit(2);
});

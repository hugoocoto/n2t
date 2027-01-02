import assert from 'node:assert/strict';
import { readdirSync, readFileSync, statSync } from 'node:fs';
import { join, relative } from 'node:path';
import { after, test } from 'node:test';
import { fileURLToPath } from 'node:url';
import axe from 'axe-core';
import { chromium } from 'playwright-core';

const root = fileURLToPath(new URL('../../site/', import.meta.url));
const origin = 'https://n2t.hugocoto.com';
const sections = ['install', 'features', 'why', 'architecture', 'compatibility', 'docs'];
const installCommand = `curl -fLO https://github.com/hugoocoto/n2t/releases/download/nightly/n2t &&
curl -fLO https://github.com/hugoocoto/n2t/releases/download/nightly/n2t.sha256 &&
sha256sum -c n2t.sha256 && chmod +x n2t && ./n2t`;
const files = new Map();
for (const entry of readdirSync(root, { recursive: true, withFileTypes: true })) {
    if (!entry.isFile()) continue;
    const path = join(entry.parentPath, entry.name);
    files.set('/' + relative(root, path), path);
}
files.set('/', files.get('/index.html'));
for (const path of ['/android', '/privacy']) files.set(path, files.get(path + '.html'));

test('authored UI and all SVGs omit Sand', () => {
    for (const [name, path] of files) {
        if (/\.(html|css|js|svg)$/.test(name)) {
            assert.doesNotMatch(readFileSync(path, 'utf8'), /\bsand\b|#c9bd99|201[,\s]+189[,\s]+153/i, name);
        }
    }
});

const logos = { logo: 'wordmark-slate', favicon: 'favicon-slate', 'app-icon': 'app-icon-slate' };
test('Dark Mirror logos match their compatibility assets and use slate, rose, slate', () => {
    for (const [name, alias] of Object.entries(logos)) {
        const svg = readFileSync(join(root, 'assets', name + '.svg'), 'utf8');
        assert.equal(svg, readFileSync(join(root, 'assets', alias + '.svg'), 'utf8'), name);
        const fills = Array.from(svg.matchAll(/<path\b[^>]*\bfill="([^"]+)"/g), match => match[1]);
        assert.deepEqual(fills, ['#CBD5E1', '#DF91AC', '#CBD5E1'], name);
    }
});

test('new assets are present and within size budgets', () => {
    for (const [name, limitKiB] of Object.entries({
        'fonts/inter.woff2': 512,
        'fonts/plex-mono.woff2': 512,
        'diagrams/workspace.svg': 512,
        'diagrams/architecture.svg': 512,
        'social/homepage.jpg': 1024,
        'social/brand.jpg': 1024,
    })) {
        const path = files.get('/assets/' + name);
        assert.ok(path, 'Missing ' + name);
        const { size } = statSync(path);
        assert.ok(size > 0 && size <= limitKiB * 1024, `${name}: ${size} bytes (limit ${limitKiB} KiB)`);
    }
});

const browser = await chromium.launch({ executablePath: process.env.CHROME || '/usr/bin/chromium' });
after(() => browser.close());

async function inspect({ file, sections, installCommand, logos }) {
    const errors = [];
    function check(ok, message) {
        if (!ok) errors.push(message);
    }

    const home = file === 'index.html';
    const canonical = location.origin + (home ? '/' : '/' + file);
    const social = location.origin + '/assets/social/' + (file === 'brand.html' ? 'brand' : 'homepage') + '.jpg';
    const meta = name => document.querySelector(`meta[name="${name}"], meta[property="${name}"]`)?.content.trim();
    check(document.title.trim() && document.documentElement.lang, 'Missing title or language');
    check(meta('viewport')?.includes('width=device-width'), 'Missing responsive viewport');
    for (const key of ['description', 'og:title', 'og:description', 'og:type']) {
        check(meta(key), 'Missing ' + key);
    }
    check(document.querySelector('link[rel=canonical]')?.href === canonical, 'Incorrect canonical URL');
    check(meta('og:url') === canonical, 'Incorrect og:url');
    check(meta('og:image') === social, 'Expected og:image ' + social);
    if (meta('twitter:image')) check(meta('twitter:image') === social, 'Incorrect Twitter image');
    check(document.querySelector('link[rel~=icon]'), 'Missing icon');

    const ids = [...document.querySelectorAll('[id]')].map(el => el.id);
    check(new Set(ids).size === ids.length, 'Duplicate IDs');
    for (const id of home ? sections : []) {
        check(document.getElementById(id)?.getClientRects().length, 'Missing or hidden #' + id);
    }
    check(document.querySelectorAll('h1').length === 1, 'Expected one h1');
    check(document.querySelector('main, [role=main]'), 'Missing main landmark');
    for (const image of document.images) {
        check(image.hasAttribute('alt'), 'Missing alt: ' + image.src);
        image.loading = 'eager';
    }
    const preview = new Image();
    preview.src = social;
    const posters = [...document.querySelectorAll('video[poster]')].map(video => {
        const poster = new Image();
        poster.src = video.poster;
        return poster;
    });
    await Promise.all([...document.images, preview, ...posters].map(async image => {
        try {
            await image.decode();
        } catch {
            errors.push('Undecodable image: ' + (image.currentSrc || image.src));
        }
    }));
    for (const [dimension, actual] of [['width', preview.naturalWidth], ['height', preview.naturalHeight]]) {
        const declared = meta('og:image:' + dimension);
        if (declared) check(Number(declared) === actual, 'Incorrect og:image:' + dimension);
    }
    await document.fonts.ready;
    const visible = el => el?.checkVisibility({ visibilityProperty: true, opacityProperty: true }) && el.getBoundingClientRect().width > 0;
    function checkAndroidButton(link, label, href) {
        check(visible(link) && link.tabIndex === 0 && link.innerText.trim().replace(/\s+/g, ' ') === label &&
            link.getAttribute('href') === href, 'Expected keyboard-accessible link: ' + label + ' → ' + href);
        const rect = link?.getBoundingClientRect();
        check(rect?.width >= 44 && rect.height >= 44, 'Expected a 44px touch target for ' + label);
    }
    if (home) {
        const promo = document.querySelector('.hero #promo video#promo-video');
        check(visible(promo) && promo.playsInline && promo.preload === 'metadata' && !promo.controls &&
            promo.tabIndex === 0 && promo.getAttribute('aria-label')?.trim() &&
            promo.getAttribute('poster') === 'assets/launch-poster-slate.webp' &&
            promo.querySelector('source[src="assets/promo.mp4"][type="video/mp4"]'),
            'Expected the keyboard-accessible launch promo in the hero');
        const sound = document.querySelector('#promo button#promo-sound');
        check(sound?.innerText.trim() && sound.hasAttribute('aria-pressed'), 'Missing promo sound toggle');
        check(document.querySelector('script[src="main.js"]'), 'Missing external main.js');
        check(document.querySelector('#install #clone-cmd')?.textContent === installCommand,
            'Expected the exact verified nightly install command');
        checkAndroidButton(document.querySelector('#install a.android-button'), 'Download for Android', '/android');
        for (const pdf of ['paper/n2t-paper.pdf', 'rfc/n2t-protocol.pdf']) {
            const url = 'https://raw.githubusercontent.com/hugoocoto/n2t/main/docs/' + pdf;
            check([...document.links].some(a => a.href === url && visible(a)), 'Missing direct link to ' + pdf);
        }

        const table = document.querySelector('table#compatibility, #compatibility table');
        const columns = ['Platform', 'Status', 'Host', 'Viewer', 'Distribution'];
        const headers = table?.querySelectorAll('thead th[scope="col"]') || [];
        check(headers.length === columns.length && columns.every((name, i) => headers[i].textContent.trim() === name),
            'Expected compatibility headers ' + columns.join(', '));

        const platforms = new Set(['Linux', 'macOS', 'FreeBSD', 'Termux', 'Android', 'Browser/WASM', 'Windows']);
        const rows = table?.querySelectorAll('tbody tr') || [];
        check(visible(table) && rows.length === platforms.size, 'Expected seven compatibility rows');
        for (const row of rows) {
            const heading = row.querySelector('th[scope="row"]');
            const name = heading?.innerText.trim();
            check(visible(heading) && platforms.delete(name), 'Unexpected or duplicate platform: ' + name);
            check(visible(heading?.querySelector('svg')), 'Missing inline platform icon for ' + name);
            if (name === 'Android') {
                check(visible(row.querySelector('a[href="/android"]')), 'Missing Android compatibility link');
            }
            for (const [i, label] of columns.entries()) {
                if (i) check(row.cells[i]?.dataset.label === label, 'Missing ' + label + ' label for ' + name);
            }
            const status = row.cells[1]?.querySelector('.status');
            check(visible(status) && status.innerText.trim(), 'Missing visible status text for ' + name);
            const dot = status && getComputedStyle(status, '::before');
            check(dot && dot.content !== 'none' && dot.display !== 'none' && dot.visibility === 'visible' &&
                Number(dot.opacity) > 0 && parseFloat(dot.width) > 0 && parseFloat(dot.height) > 0 &&
                dot.backgroundColor !== 'rgba(0, 0, 0, 0)', 'Missing visible status dot for ' + name);
        }

        const mobile = innerWidth <= 640;
        for (const name of ['workspace', 'architecture']) {
            const image = document.querySelector('img[src$="/' + name + '.svg"]');
            check(image?.alt.trim() && visible(image) === !mobile, 'Incorrect ' + name + ' diagram or visibility');
        }
        const flows = [...document.querySelectorAll('.diagram-flow')];
        check(flows.length === 2 && flows.every(el => el.textContent.trim() && visible(el) === mobile),
            'Expected two text flows in place of diagrams through 640px');

        const bars = [...document.querySelectorAll('.perf-bar')];
        check(bars.length === 6 && bars.every(visible), 'Expected six visible performance bars');
        const metrics = [
            [/SSH/i, /downstream/i, '1,107,264 B', '28,664 B', '38.6'],
            [/SSH/i, /Zstd/i, /upstream/i, '67,581 B', '1,041 B', '64.9'],
            [/emulated/i, /plaintext/i, /WAN/i, /median/i, '97.0 ms', '48.5 ms', '2.0'],
        ];
        for (const [index, fields] of metrics.entries()) {
            const [full, small] = bars.slice(index * 2, index * 2 + 2);
            if (!small) break;
            const group = full.closest('.row');
            check(group?.contains(small), 'Expected two performance bars in the same row');
            if (!group) continue;
            const text = group.innerText.replace(/\s+/g, ' ').replace(/×/g, 'x');
            for (const field of fields.slice(0, -1)) {
                check(typeof field === 'string' ? text.includes(field) : field.test(text), 'Missing ' + field + ' in ' + text);
            }
            const [before, after, factor] = fields.slice(-3);
            check(text.includes(factor + 'x'), 'Missing ' + factor + 'x in ' + text);
            const value = label => parseFloat(label.replaceAll(',', ''));
            const expected = full.getBoundingClientRect().width * value(after) / value(before);
            const actual = small.getBoundingClientRect().width;
            check(Math.abs(actual - expected) < 1, after + ' bar width ' + actual + ', expected ' + expected);
        }
    } else if (file === 'android') {
        const steps = document.querySelector('ol.android-steps')?.querySelectorAll(':scope > li') || [];
        const actions = [
            ['Join the testers group', 'https://groups.google.com/g/n2t-android-testers'],
            ['Become a tester', 'https://play.google.com/apps/testing/org.n2t.android'],
            ['Install n2t', 'https://play.google.com/store/apps/details?id=org.n2t.android'],
        ];
        check(steps.length === actions.length, 'Expected three ordered Android steps');
        for (const [i, [label, href]] of actions.entries()) {
            checkAndroidButton(steps[i]?.querySelector('a.android-button'), label, href);
        }
        const guidance = document.querySelector('main')?.innerText.replace(/\s+/g, ' ') || '';
        for (const pattern of [
            /closed alpha/i, /(?:same|one) Google account/i, /Play Store/i,
            /automatic/i, /(?:no|without)\b.*approval|approval (?:is )?not/i,
            /accept.*invit/i, /enrol.*once|one[- ]time enrol/i,
            /updates?.*Google Play|Google Play.*updates?/i,
        ]) {
            check(pattern.test(guidance), 'Missing Android guidance: ' + pattern);
        }
        for (const href of ['https://github.com/hugoocoto/n2t/issues', '/privacy']) {
            check(visible(document.querySelector(`a[href="${href}"]`)), 'Missing Android link: ' + href);
        }
    } else {
        for (const name of Object.keys(logos)) {
            const path = 'assets/' + name + '.svg';
            check(document.querySelector(`a[download][href="${path}"] img[src="${path}"]`),
                'Expected matching preview and download for ' + path);
        }
    }
    const { scrollWidth, clientWidth } = document.documentElement;
    check(scrollWidth <= clientWidth, `Horizontal overflow: ${scrollWidth} > ${clientWidth}`);
    const refs = [...document.querySelectorAll('a[href], link[href], [src], [poster]')].flatMap(el =>
        ['href', 'src', 'poster'].filter(attr => el.hasAttribute(attr)).map(attr => ({
            ref: el.getAttribute(attr), resource: attr !== 'href' || !el.matches('a'),
        })));
    return { errors, refs, ids };
}

async function keyboardNavigation(page, home, js) {
    const count = await page.locator('a, button, summary, [tabindex], input, select, textarea').count();
    for (let i = 0; i <= count; i++) {
        await page.keyboard.press('Tab');
        const focused = page.locator(':focus');
        const link = await page.evaluate(() => document.activeElement.href);
        if (link) {
            const { origin: host, pathname, hash } = new URL(link);
            if (host !== origin) continue;
            if (home ? !sections.includes(hash.slice(1)) : !['/', '/index.html'].includes(pathname)) continue;
            assert.ok(await focused.isVisible(), 'Navigation link is invisible on focus');
            await page.keyboard.press('Enter');
            await page.waitForURL(link);
            if (home) {
                await page.waitForFunction(id => {
                    const rect = document.getElementById(id).getBoundingClientRect();
                    return rect.top < innerHeight && rect.bottom > 0;
                }, hash.slice(1));
            }
            return;
        }
        if (await page.evaluate(() => document.activeElement.matches('summary')) ||
            (js && await focused.and(page.getByRole('button', { name: /menu|navigation/i })).count())) {
            await page.keyboard.press('Enter');
        }
    }
    assert.fail('No keyboard route to ' + (home ? 'a home section' : 'the homepage'));
}

async function copyCommands(page) {
    await page.evaluate(() => navigator.clipboard.writeText(''));
    await page.locator('#copy-btn').press('Enter');
    await page.waitForFunction(async () => (await navigator.clipboard.readText()).length > 0);
    assert.equal(await page.evaluate(() => navigator.clipboard.readText()), installCommand);
}

async function audit(page, session) {
    // Axe needs timers. Enable them temporarily on the already loaded script-free document.
    if (session) {
        await session.send('Emulation.setScriptExecutionDisabled', { value: false });
    }
    await page.evaluate(axe.source);
    const violations = await page.evaluate(async () => {
        const results = await window.axe.run({ runOnly: ['wcag2a', 'wcag2aa', 'wcag21a', 'wcag21aa'] });
        return results.violations.flatMap(rule => rule.nodes.map(node =>
            `${rule.id} ${node.target}: ${node.failureSummary}`));
    });
    if (session) await session.send('Emulation.setScriptExecutionDisabled', { value: true });
    return violations;
}

async function serveSite(page, fail) {
    await page.route('**/*', route => {
        const url = new URL(route.request().url());
        const path = url.origin === origin && files.get(decodeURIComponent(url.pathname));
        if (path) return route.fulfill({ path });
        fail('Unexpected request: ' + url.href);
        return route.fulfill({ status: 404 });
    });
}

test('Hero promo respects visibility, sound, keyboard controls and reduced motion', async t => {
    const page = await browser.newPage({ reducedMotion: 'reduce', viewport: { width: 1024, height: 900 } });
    t.after(() => page.close());
    page.setDefaultTimeout(4000);
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    await serveSite(page, message => errors.push(message));
    await page.addInitScript(() => {
        window.playAttempts = [];
        const play = HTMLMediaElement.prototype.play;
        HTMLMediaElement.prototype.play = function () {
            window.playAttempts.push(this.muted);
            // Exercise the audible autoplay fallback regardless of Chromium's autoplay policy.
            if (window.playAttempts.length === 1 && !this.muted) {
                return Promise.reject(new DOMException('Autoplay blocked', 'NotAllowedError'));
            }
            return play.call(this);
        };
    });
    await page.goto(origin);
    const hero = page.locator('#promo-video');
    const sound = page.locator('#promo-sound');
    await page.evaluate(() => document.fonts.ready);
    // Chromium builds without H.264 can still exercise native play and pause events.
    await hero.evaluate(video => {
        if (!video.canPlayType('video/mp4; codecs="avc1.64002A"')) {
            const canvas = document.createElement('canvas');
            video.srcObject = canvas.captureStream();
            canvas.getContext('2d').fillRect(0, 0, canvas.width, canvas.height);
        }
    });
    async function show(fraction) {
        await hero.evaluate((video, fraction) => {
            const rect = video.getBoundingClientRect();
            const bottom = fraction === 1 ? (innerHeight + rect.height) / 2 : rect.height * fraction;
            scrollBy({ top: rect.bottom - bottom, behavior: 'instant' });
        }, fraction);
        await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
    }
    const expectPaused = paused => page.waitForFunction(value => {
        const video = document.querySelector('#promo-video');
        return video.paused === value && (value || video.readyState >= video.HAVE_CURRENT_DATA);
    }, paused);
    async function expectMuted(muted) {
        assert.equal(await hero.evaluate(video => video.muted), muted);
        assert.equal(await sound.getAttribute('aria-pressed'), String(!muted));
        const label = muted ? 'Sound off · Click for audio' : 'Mute';
        assert.equal(await sound.innerText(), label);
        assert.equal(await sound.and(page.getByRole('button', { name: label, exact: true })).count(), 1,
            'Sound button accessible name should match ' + label);
    }

    await show(1);
    await expectMuted(false);
    assert.deepEqual(await page.evaluate(() => window.playAttempts), []);
    await page.emulateMedia({ reducedMotion: 'no-preference' });
    await expectPaused(false);
    assert.deepEqual(await page.evaluate(() => window.playAttempts), [false, true]);
    await expectMuted(true);
    await sound.press('Enter');
    await expectMuted(false);
    await sound.press('Space');
    await expectMuted(true);
    await show(0.34);
    await expectPaused(true);
    await show(0.36);
    await expectPaused(false);
    await expectMuted(true);

    await page.emulateMedia({ reducedMotion: 'reduce' });
    await expectPaused(true);
    await show(0);
    await show(1);
    assert.deepEqual(await page.evaluate(() => window.playAttempts), [false, true, false, true]);
    await hero.press('Space');
    await expectPaused(false);
    await hero.press('Enter');
    await expectPaused(true);
    await page.emulateMedia({ reducedMotion: 'no-preference' });
    await show(0);
    await show(1);
    assert.ok(await hero.evaluate(video => video.paused));
    await sound.press('Enter');
    await expectMuted(false);
    await expectPaused(false);

    await sound.evaluate(button => button.blur());
    await page.waitForFunction(() => getComputedStyle(document.querySelector('#promo-sound')).opacity === '0');
    await hero.focus();
    await page.waitForFunction(() => getComputedStyle(document.querySelector('#promo-sound')).opacity === '1');
    const fades = () => page.locator('.bg-frame, #promo-sound').evaluateAll(elements => elements.map(el => {
        const style = getComputedStyle(el);
        return style.transitionProperty === 'opacity' && parseFloat(style.transitionDuration) > 0;
    }));
    assert.ok((await fades()).every(Boolean));
    await page.locator('#why').evaluate(section => section.scrollIntoView({ block: 'center', behavior: 'instant' }));
    await expectPaused(true);
    await page.waitForFunction(() => document.querySelectorAll('.bg-frame')[1].classList.contains('is-active'));
    await page.emulateMedia({ reducedMotion: 'reduce' });
    await page.waitForFunction(() => document.querySelector('.bg-frame').classList.contains('is-active'));
    assert.ok(!(await fades()).some(Boolean));
    assert.deepEqual(errors, []);
});

for (const js of [true, false]) {
    for (const width of [320, 390, 480, 640, 641, 768, 1024, 1440]) {
        test(`${width}px, JavaScript ${js ? 'on' : 'off'}`, { timeout: 45000 }, async t => {
            const errors = new Set();
            const ids = new Map();
            const fragments = [];
            for (const file of ['index.html', 'brand.html', 'android']) {
                const home = file === 'index.html';
                const page = await browser.newPage({
                    viewport: { width, height: home && width === 320 ? 568 : 900 },
                    reducedMotion: js ? 'no-preference' : 'reduce',
                    permissions: ['clipboard-read', 'clipboard-write'],
                    serviceWorkers: 'block',
                });
                t.after(() => page.close());
                const session = !js && await page.context().newCDPSession(page);
                if (session) await session.send('Emulation.setScriptExecutionDisabled', { value: true });
                page.setDefaultTimeout(4000);
                const fail = message => errors.add(file + ': ' + message);
                page.on('pageerror', error => fail(error.message));
                page.on('console', message => {
                    if (message.type() === 'error') fail(message.text());
                });
                await serveSite(page, fail);
                await page.addInitScript(js => {
                    const allowHero = js && ['/', '/index.html'].includes(location.pathname);
                    document.addEventListener('play', ({ target }) => {
                        if (!allowHero || !target.matches('#promo-video')) {
                            console.error('Media started without input');
                        }
                    }, true);
                }, js);
                await page.goto(origin + '/' + file);
                const result = await page.evaluate(inspect, { file, sections, installCommand, logos });
                result.errors.forEach(fail);
                ids.set('/' + file, result.ids);
                for (const { ref, resource } of result.refs) {
                    if (!ref.trim() || !URL.canParse(ref, page.url())) {
                        fail('Invalid link: ' + ref);
                        continue;
                    }
                    const url = new URL(ref, page.url());
                    if (url.origin !== origin) {
                        if (file === 'android' && resource) fail('External resource: ' + ref);
                        if (!['https:', 'mailto:', 'tel:', 'data:'].includes(url.protocol)) fail('Invalid URL: ' + ref);
                        continue;
                    }
                    const path = decodeURIComponent(url.pathname);
                    if (!files.get(path)) fail('Missing file: ' + ref);
                    if (url.hash) fragments.push({ path, hash: decodeURIComponent(url.hash.slice(1)), fail });
                }
                (await audit(page, session)).forEach(fail);
                if (await page.evaluate(allowHero => [...document.querySelectorAll('video, audio')].some(m =>
                    m.autoplay || ((!allowHero || !m.matches('#promo-video')) &&
                        (!m.paused || m.played.length))), home && js)) fail('Unexpected autoplay');
                try {
                    await keyboardNavigation(page, home, js);
                    if (home && js) await copyCommands(page);
                } catch (error) {
                    fail(error.message);
                }
            }
            for (const { path, hash, fail } of fragments) {
                const targets = ids.get(path === '/' ? '/index.html' : path);
                if (targets && !targets.includes(hash)) fail(`Broken fragment: ${path}#${hash}`);
            }
            assert.equal(errors.size, 0, [...errors].join('\n'));
        });
    }
}

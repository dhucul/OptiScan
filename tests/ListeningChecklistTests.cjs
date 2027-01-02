// Run after building OptiScan.PregapScan.Tests in Release x64.
const { test } = require('node:test');
const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const path = require('node:path');
const { chromium } = require('playwright');

test('a long listening checklist brings selected controls into view and prints all tracks', async t => {
    const exe = path.join(__dirname, '../x64/Release/OptiScan.PregapScan.Tests.exe');
    const html = execFileSync(exe, ['--listening-checklist'], { encoding: 'utf8' });
    const browser = await chromium.launch({ channel: 'msedge' });
    t.after(() => browser.close());
    const page = await browser.newPage({ viewport: { width: 360, height: 740 }, hasTouch: true });
    page.setDefaultTimeout(5000);
    await page.setContent(html);
    const link = n => page.locator('a[href="#track-' + n + '"]');
    const modes = n => page.locator('#track-' + n + ' select');
    assert.equal(await page.locator('.rail a').count(), 99);
    assert.ok((await modes(1).first().boundingBox()).y > page.viewportSize().height);

    await link(2).tap();
    assert.equal(await page.locator('fieldset:visible').count(), 1);
    for (const control of await modes(2).all()) {
        const box = await control.boundingBox();
        assert.ok(box && box.y >= 0 && box.y + box.height <= page.viewportSize().height);
        await control.selectOption({ index: 1 });
    }
    await link(1).press('Enter');
    assert.ok(await modes(1).first().evaluate(el => document.activeElement === el));
    assert.match(await page.locator('#track-1').innerText(), /32-frame pregap after advanced recovery/);
    await link(2).tap();
    assert.equal(await modes(2).last().inputValue(), 'Plays correctly');
    await page.emulateMedia({ media: 'print' });
    assert.equal(await page.locator('fieldset:visible').count(), 99);
});

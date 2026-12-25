// Run with node --test tests/SurfaceMapTests.cjs, with Playwright and Edge available.
const { test, before, after } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { chromium } = require('playwright');

const template = fs.readFileSync(path.join(__dirname, '../assets/SurfaceMap.html'), 'utf8');
const mixed = {
    tracks: [[1, 0, 0, 25999], [3, 45000, 45000, 299999]],
    runs: [[26000, 0], [19000, -2], [255000, 0]]
};
let browser;
before(async () => { browser = await chromium.launch({ channel: 'msedge' }); });
after(async () => { await browser?.close(); });

async function report(t, data = mixed) {
    const page = await browser.newPage({ viewport: { width: 1440, height: 960 } });
    const errors = [];
    page.on('pageerror', err => errors.push(err.message));
    t.after(async () => { await page.close(); assert.deepEqual(errors, []); });
    const scan = { velocity: 0, pitch: 0, ...data };
    await page.setContent(template.replace('/*OPTISCAN_DATA*/', JSON.stringify(scan)));
    return page;
}

async function whitePhoto(page) {
    const png = await page.evaluate(() => {
        const c = document.createElement('canvas');
        c.width = c.height = 64;
        const ctx = c.getContext('2d');
        ctx.fillStyle = 'white';
        ctx.fillRect(0, 0, 64, 64);
        return c.toDataURL().split(',')[1];
    });
    await page.locator('#photo').setInputFiles({
        name: 'white.png', mimeType: 'image/png', buffer: Buffer.from(png, 'base64')
    });
    await page.locator('#mark').waitFor();
}

test('review sectors stay visible and mixed sectors retain counted and disputed pointers', async t => {
    const page = await report(t, { tracks: [[1,0,0,299999]],
        runs: [[100000,0],[1,-3,1],[99999,0],[1,1,2],[99999,0]] });
    assert.equal(await page.locator('#total').innerText(),'300,000');
    assert.deepEqual(await page.locator('#legend strong').allInnerTexts(),['299,998','1','0','0','1']);
    assert.equal(await page.locator('#status').innerText(),'Review');
    assert.equal(await page.locator('#errors').innerText(),'0 counted · 1 unconfirmed');
    await page.locator('#next').click();
    assert.equal(await page.locator('#lba').inputValue(),'200000');
    assert.equal(await page.locator('#status').innerText(),'Weak');
    assert.equal(await page.locator('#errors').innerText(),'1 · 2 unconfirmed');
    const pixel = await page.evaluate(() => {
        const [x,y] = atAngle(theta(100000)+0.1, radius(100000.5)*unit);
        return [...map.getContext('2d').getImageData(mid+x,mid+y,1,1).data];
    });
    assert.ok(pixel[2]>pixel[1]+60 && pixel[0]>pixel[1]);
    await page.locator('#prev').click();
    assert.equal(await page.locator('#lba').inputValue(),'100000');
});

test('a good sector on the next turn cannot repaint a failed read green', async t => {
    const page = await report(t, { tracks: [[1, 0, 0, 299999]], runs: [[100000, 0], [1, -1], [199999, 0]] });
    const pixel = () => page.evaluate(() => {
        const [x,y] = atAngle(theta(100000) + 0.1, radius(100000.5) * unit);
        return [...map.getContext('2d').getImageData(mid + x, mid + y, 1, 1).data];
    });
    const address = page.locator('#lba');
    await address.fill('1');
    await address.press('Enter');
    const original = await pixel();
    assert.ok(original[0] > original[1] + 100);
    await address.fill('100015');
    await address.press('Enter');
    assert.equal(await page.locator('#status').innerText(), 'Good');
    assert.deepEqual(await pixel(), original);
});

test('the gray part of a mixed bin selects its unscanned LBA, even after rotation', async t => {
    const page = await report(t);
    for (const key of [null, 'ArrowRight', 'End']) {
        if (key) await page.locator('#angle').press(key);
        await page.evaluate(() => {
            const b = map.getBoundingClientRect();
            map.dispatchEvent(new PointerEvent('pointerdown', {
                clientX: b.x + b.width * (0.5 + 29.04 / 140), clientY: b.y + b.height / 2
            }));
        });
        assert.equal(await page.locator('#status').innerText(), 'Unscanned');
        assert.equal(await page.locator('#lba').inputValue(), '26792');
    }
});

test('the full-opacity map and its PNG cover a white photo with gray in a data gap', async t => {
    const page = await report(t);
    await whitePhoto(page);
    await page.locator('#opacity').press('End');
    const gray = [87, 101, 120, 255];
    assert.deepEqual(await page.evaluate(() =>
        [...map.getContext('2d').getImageData(mid + 30.25 * unit, mid, 1, 1).data]), gray);
    const download = page.waitForEvent('download');
    await page.locator('#export').click();
    const png = fs.readFileSync(await (await download).path()).toString('base64');
    const exportedPixel = await page.evaluate(async data => {
        const img = new Image();
        img.src = 'data:image/png;base64,' + data;
        await img.decode();
        const ctx = document.createElement('canvas').getContext('2d');
        ctx.drawImage(img, Math.floor(mid + 30.25 * unit), mid + 83, 1, 1, 0, 0, 1, 1);
        return [...ctx.getImageData(0, 0, 1, 1).data];
    }, png);
    assert.deepEqual(exportedPixel, gray);
});

test('leaving the rim or crossing the spindle ends a trace until the next press', async t => {
    const page = await report(t);
    await whitePhoto(page);
    await page.locator('#mark').click();
    for (const [x,y] of [[-46,-65], [0,0]]) {
        const b = await page.locator('#map').boundingBox();
        const move = (u,v) => page.mouse.move(b.x + b.width * (0.5 + u/140), b.y + b.height * (0.5 + v/140));
        await move(-30,-26);
        await page.mouse.down();
        await move(-46,-37);
        await move(x,y);
        await move(46,-37);
        await page.mouse.up();
        assert.ok(await page.evaluate(() => marks.length === 1 && marks[0].every(([px]) => px < 0)));
        await page.locator('#undo').click();
        assert.ok(await page.locator('#undo').isDisabled());
    }
});

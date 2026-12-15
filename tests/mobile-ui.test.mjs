import test from 'node:test';
import assert from 'node:assert/strict';
import { dockFitsBelowPicture, ROOMY_DOCK_SCALE } from '../web/mobile-ui.js';

// The dock is 100px tall before scaling (plus the safe area on iPhones).
const DOCK = 100;

test('bigger dock on portrait phones showing a wide desktop', () => {
  // 16:9 desktop on a 384x832 phone: 216px picture, 308px band below it.
  assert.equal(dockFitsBelowPicture(384, 832, 1920, 1080, DOCK), true);
  // 320x568 (iPhone SE, 1st gen): 180px picture, 194px band.
  assert.equal(dockFitsBelowPicture(320, 568, 1920, 1080, DOCK), true);
  // iPhone 13 mini with a 34px home-bar inset: band 307px vs 134px * 1.4.
  assert.equal(dockFitsBelowPicture(375, 812, 1920, 1080, DOCK + 34), true);
  // Portrait tablet.
  assert.equal(dockFitsBelowPicture(820, 1180, 1920, 1080, DOCK), true);
});

test('normal dock when it would cover the picture', () => {
  // Landscape phone: the picture fills the height.
  assert.equal(dockFitsBelowPicture(832, 384, 1920, 1080, DOCK), false);
  // Landscape tablet: only a 78px band below the picture.
  assert.equal(dockFitsBelowPicture(1180, 820, 1920, 1080, DOCK), false);
  // "Match my screen": the host matches the phone, so there is no band at all.
  assert.equal(dockFitsBelowPicture(390, 844, 390, 844, DOCK), false);
});

test('no video or no layout yet means the normal dock', () => {
  assert.equal(dockFitsBelowPicture(384, 832, 0, 0, DOCK), false);
  assert.equal(dockFitsBelowPicture(0, 0, 1920, 1080, DOCK), false);
  assert.equal(dockFitsBelowPicture(384, 832, NaN, 1080, DOCK), false);
});

test('the threshold is the dock height at the bigger scale', () => {
  // 1000px tall stage, picture 1000 - 2 * band tall.
  const band = DOCK * ROOMY_DOCK_SCALE;
  const pictureHeight = 1000 - 2 * band;
  assert.equal(dockFitsBelowPicture(1000, 1000, 1000, pictureHeight, DOCK), true);
  assert.equal(dockFitsBelowPicture(1000, 1000, 1000, pictureHeight + 2, DOCK), false);
  // 4:3 desktop on a short phone: 270px picture, 185px band, 140px dock: fits...
  assert.equal(dockFitsBelowPicture(360, 640, 1024, 768, DOCK), true);
  // ...but not once a 34px home-bar inset is scaled up too (134 * 1.4 = 187.6).
  assert.equal(dockFitsBelowPicture(360, 640, 1024, 768, DOCK + 34), false);
});

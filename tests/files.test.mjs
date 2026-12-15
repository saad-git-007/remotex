import test from 'node:test';
import assert from 'node:assert/strict';
import { breadcrumbs, joinPath, parentPath, sortEntries } from '../web/files.js';

test('joinPath and parentPath walk folders relative to home', () => {
  assert.equal(joinPath('', 'Documents'), 'Documents');
  assert.equal(joinPath('Documents', 'Invoices 2026'), 'Documents/Invoices 2026');
  assert.equal(parentPath('Documents/Invoices 2026'), 'Documents');
  assert.equal(parentPath('Documents'), '');
  assert.equal(parentPath(''), '');
});

test('breadcrumbs start at home and end at the folder shown', () => {
  assert.deepEqual(breadcrumbs('', 'Home'), [{ label: 'Home', path: '' }]);
  assert.deepEqual(breadcrumbs('Documents/Invoices 2026', 'Home'), [
    { label: 'Home', path: '' },
    { label: 'Documents', path: 'Documents' },
    { label: 'Invoices 2026', path: 'Documents/Invoices 2026' },
  ]);
});

test('sortEntries puts folders first, orders numbers naturally and hides dot files', () => {
  const entries = [
    { name: 'photo_10.jpg', dir: false, hidden: false },
    { name: '.config', dir: true, hidden: true },
    { name: 'photo_2.jpg', dir: false, hidden: false },
    { name: 'Music', dir: true, hidden: false },
    { name: 'a.txt', dir: false, hidden: false },
    { name: 'Documents', dir: true, hidden: false },
  ];
  assert.deepEqual(sortEntries(entries, false).map((e) => e.name),
    ['Documents', 'Music', 'a.txt', 'photo_2.jpg', 'photo_10.jpg']);
  assert.deepEqual(sortEntries(entries, true).map((e) => e.name),
    ['.config', 'Documents', 'Music', 'a.txt', 'photo_2.jpg', 'photo_10.jpg']);
});

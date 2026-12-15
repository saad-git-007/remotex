import test from 'node:test';
import assert from 'node:assert/strict';
import { setViewerOffer } from '../web/codec.js';

// H.264 offers as browsers make them: each profile once without and once with
// packetization-mode=1, all at level 3.1 (…1f).
const CHROME_LINUX = [
  'v=0',
  'm=video 9 UDP/TLS/RTP/SAVPF 102 103 104 105 106 107 108 109',
  'a=rtpmap:102 H264/90000',
  'a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42001f',
  'a=rtpmap:103 H264/90000',
  'a=fmtp:103 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f',
  'a=rtpmap:104 H264/90000',
  'a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=42e01f',
  'a=rtpmap:105 H264/90000',
  'a=fmtp:105 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f',
  'a=rtpmap:106 H264/90000',
  'a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=4d001f',
  'a=rtpmap:107 H264/90000',
  'a=fmtp:107 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d001f',
  'a=rtpmap:108 H264/90000',
  'a=fmtp:108 level-asymmetry-allowed=1;packetization-mode=0;profile-level-id=f4001f',
  'a=rtpmap:109 H264/90000',
  'a=fmtp:109 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=f4001f',
  '',
].join('\r\n');

const SAFARI = [
  'v=0',
  'm=video 9 UDP/TLS/RTP/SAVPF 96 98',
  'a=rtpmap:96 H264/90000',
  'a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640c1f',
  'a=rtpmap:98 H264/90000',
  'a=fmtp:98 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f',
  '',
].join('\r\n');

function installBrowser(decodes) {
  const store = new Map();
  const checked = [];
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      userAgent: 'test',
      mediaCapabilities: {
        async decodingInfo({ video }) {
          checked.push(video.contentType);
          const ok = decodes(video);
          return { supported: ok, smooth: ok, powerEfficient: false };
        },
      },
    },
  });
  globalThis.localStorage = {
    getItem: (k) => (store.has(k) ? store.get(k) : null),
    setItem: (k, v) => store.set(k, String(v)),
  };
  return checked;
}

function fakePeer(sdp) {
  return {
    local: null,
    async createOffer() { return { type: 'offer', sdp }; },
    async setLocalDescription(desc) { this.local = desc; },
  };
}

const levelsIn = (sdp) => sdp.split('\r\n')
  .filter((l) => l.startsWith('a=fmtp:'))
  .map((l) => `${/packetization-mode=(\d)/.exec(l)[1]}:${/profile-level-id=(\w+)/.exec(l)[1]}`);

const display1080 = { pixelWidth: 1920, pixelHeight: 1080 };

test('Chrome on Linux: every packetization-mode=1 profile, Main included, is raised to level 4.2 for 1080p60', async () => {
  installBrowser(() => true);
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264');
  assert.deepEqual(levelsIn(pc.local.sdp), [
    '0:42001f', '1:42002a',
    '0:42e01f', '1:42e02a',
    '0:4d001f', '1:4d002a',
    '0:f4001f', '1:f4002a',
  ]);
});

test('Safari: High and Constrained Baseline are still raised', async () => {
  installBrowser(() => true);
  const pc = fakePeer(SAFARI);
  await setViewerOffer(pc, display1080, 60, 'H264');
  assert.deepEqual(levelsIn(pc.local.sdp), ['1:640c2a', '1:42e02a']);
});

test('a profile is raised only as far as the decoder reports smooth playback', async () => {
  // Main fails the level 4.2 check and falls back to 4.0; the other profiles reach 4.2.
  const checked = installBrowser(({ contentType }) => !/profile-level-id=4d002a/.test(contentType));
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264');
  const levels = levelsIn(pc.local.sdp);
  assert.ok(levels.includes('1:4d0028'), levels.join(' '));
  assert.ok(levels.includes('1:42e02a'), levels.join(' '));
  assert.ok(checked.some((c) => c.endsWith('profile-level-id=4d002a')));
});

test('nothing is raised when the decoder cannot do more than level 3.1', async () => {
  installBrowser(() => false);
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264');
  assert.equal(pc.local.sdp, CHROME_LINUX);
});

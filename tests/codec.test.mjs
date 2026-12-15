import test from 'node:test';
import assert from 'node:assert/strict';
import { setViewerOffer } from '../web/codec.js';

// H.264 codecs as browsers list them: each profile without and with packetization-mode=1,
// all at level 3.1 (…1f), plus VP8 and RTX.
const h264 = (pm, id) => ({ mimeType: 'video/H264', clockRate: 90000,
  sdpFmtpLine: `level-asymmetry-allowed=1;packetization-mode=${pm};profile-level-id=${id}` });
const OTHERS = [{ mimeType: 'video/VP8', clockRate: 90000 }, { mimeType: 'video/rtx', clockRate: 90000 }];
const CHROME_LINUX = [
  h264(0, '42001f'), h264(1, '42001f'), h264(0, '42e01f'), h264(1, '42e01f'),
  h264(0, '4d001f'), h264(1, '4d001f'), h264(0, 'f4001f'), h264(1, 'f4001f'), ...OTHERS,
];
const SAFARI = [h264(1, '640c1f'), h264(1, '42e01f'), ...OTHERS];

function sdpFor(codecs) {
  const pts = codecs.map((_, i) => 96 + i);
  const lines = ['v=0', `m=video 9 UDP/TLS/RTP/SAVPF ${pts.join(' ')}`];
  codecs.forEach((c, i) => {
    lines.push(`a=rtpmap:${pts[i]} ${c.mimeType.split('/')[1]}/${c.clockRate}`);
    if (c.sdpFmtpLine) lines.push(`a=fmtp:${pts[i]} ${c.sdpFmtpLine}`);
  });
  return lines.join('\r\n') + '\r\n';
}

// A peer whose offers follow the transceiver's codec preferences, like a browser's.
function fakePeer(codecs, { canPrefer = true } = {}) {
  let preferred = codecs;
  const transceiver = canPrefer ? { setCodecPreferences(list) { preferred = list; } } : {};
  return {
    local: null,
    codecPrefs: canPrefer ? { transceiver, codecs } : {},
    async createOffer() { return { type: 'offer', sdp: sdpFor(preferred) }; },
    async setLocalDescription(desc) { this.local = desc; },
  };
}

function installBrowser(decodes) {
  const store = new Map();
  const checked = [];
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      userAgent: 'test',
      mediaCapabilities: {
        async decodingInfo({ video }) {
          checked.push(video.contentType.replace(/.*profile-level-id=/, ''));
          const ok = decodes(video.contentType.replace(/.*profile-level-id=/, ''));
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

const offered = (sdp) => sdp.split('\r\n')
  .filter((l) => l.includes('profile-level-id='))
  .map((l) => `${/packetization-mode=(\d)/.exec(l)[1]}:${/profile-level-id=(\w+)/.exec(l)[1]}`);

// The host's choice, as TailRTC's score_h264_entry() makes it: packetization-mode=1,
// then High > Main > Constrained Baseline > other, then the level.
function hostPick(sdp) {
  const rank = (id) => /^640c|^6400/i.test(id) ? 500 : /^4d00|^4d40/i.test(id) ? 300 : /^42e0/i.test(id) ? 200 : 100;
  return offered(sdp).map((e) => {
    const [pm, id] = e.split(':');
    return { id, score: (pm === '1' ? 1000 : 0) + rank(id) + parseInt(id.slice(-2), 16) };
  }).sort((a, b) => b.score - a.score)[0].id;
}

const display1080 = { pixelWidth: 1920, pixelHeight: 1080 };

test('Chrome on Linux: every packetization-mode=1 profile, Main included, is raised to level 4.2 for 1080p60', async () => {
  installBrowser(() => true);
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.deepEqual(offered(pc.local.sdp), [
    '0:42001f', '1:42002a', '0:42e01f', '1:42e02a',
    '0:4d001f', '1:4d002a', '0:f4001f', '1:f4002a',
  ]);
  assert.equal(hostPick(pc.local.sdp), '4d002a');
});

test('Safari: High and Constrained Baseline are still raised', async () => {
  installBrowser(() => true);
  const pc = fakePeer(SAFARI);
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.deepEqual(offered(pc.local.sdp), ['1:640c2a', '1:42e02a']);
  assert.equal(hostPick(pc.local.sdp), '640c2a');
});

test('a profile that falls short of another is left out, so the host cannot pick it', async () => {
  // Main fails the level 4.2 check and only reaches 4.0; the other profiles reach 4.2.
  const checked = installBrowser((id) => id !== '4d002a');
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.ok(checked.includes('4d002a') && checked.includes('4d0028'), checked.join(' '));
  assert.deepEqual(offered(pc.local.sdp), [
    '0:42001f', '1:42002a', '0:42e01f', '1:42e02a', '0:f4001f', '1:f4002a',
  ]);
  assert.equal(hostPick(pc.local.sdp), '42e02a');
  assert.match(pc.local.sdp, /VP8\/90000/);
});

test('a profile that cannot be raised at all is left out as well', async () => {
  installBrowser((id) => !id.startsWith('4d00'));
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.ok(!/profile-level-id=4d00/.test(pc.local.sdp));
  assert.equal(hostPick(pc.local.sdp), '42e02a');
});

test('without setCodecPreferences the raised offer is still used', async () => {
  installBrowser((id) => id !== '4d002a');
  const pc = fakePeer(CHROME_LINUX, { canPrefer: false });
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.ok(offered(pc.local.sdp).includes('1:4d0028'));
  assert.ok(offered(pc.local.sdp).includes('1:42e02a'));
});

test('a profile above what the screen needs does not push others out', async () => {
  // A native level 5.1 Constrained Baseline next to High raised to the 4.2 the screen needs.
  installBrowser(() => true);
  const pc = fakePeer([h264(1, '640c1f'), h264(1, '42e033'), ...OTHERS]);
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.deepEqual(offered(pc.local.sdp), ['1:640c2a', '1:42e033']);
  assert.equal(hostPick(pc.local.sdp), '640c2a');
});

test('nothing changes when the decoder cannot do more than level 3.1', async () => {
  installBrowser(() => false);
  const pc = fakePeer(CHROME_LINUX);
  await setViewerOffer(pc, display1080, 60, 'H264', pc.codecPrefs);
  assert.equal(pc.local.sdp, sdpFor(CHROME_LINUX));
});

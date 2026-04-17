/**
 * XKCD Reader — PebbleKit JS (watchapp companion)
 *
 * Loads the current XKCD on start. On REQUEST_RANDOM from the watch,
 * picks a random comic number (1..latest-known) and streams that one.
 * Reuses the same bitmap transport as the watchface: fetch PNG, decode
 * with UPNG, bilinear resize, Floyd-Steinberg dither to 1-bit, chunk.
 */

var UPNG = require('./upng.js');

// Platform-sized viewport + bitmap caps. 'platform' is filled in from
// Pebble.getActiveWatchInfo() at ready time. The caps match main.c's
// per-platform MAX_IMG_W/MAX_IMG_H so we never overrun the watch heap.
var PLATFORM_CONFIG = {
  aplite:  { vw: 144, vh: 148, maxW: 200, maxH: 260 },
  diorite: { vw: 144, vh: 148, maxW: 200, maxH: 260 },
  basalt:  { vw: 144, vh: 148, maxW: 288, maxH: 360 },
  chalk:   { vw: 180, vh: 160, maxW: 288, maxH: 360 },
  flint:   { vw: 144, vh: 148, maxW: 288, maxH: 360 },
  emery:   { vw: 200, vh: 208, maxW: 400, maxH: 520 },
  gabbro:  { vw: 260, vh: 240, maxW: 400, maxH: 520 },
};
var VIEWPORT_W = 200;
var VIEWPORT_H = 208;
var MAX_W = 400;
var MAX_H = 520;
var CHUNK_SIZE = 512;

var s_max_num = null;     // cached latest comic number
var sendQueue = [];
var sending = false;

function pebbleStride(w) {
  var bpr = Math.ceil(w / 8);
  return Math.ceil(bpr / 4) * 4;
}

function sendStatus(text) {
  Pebble.sendAppMessage({ 'STATUS_MSG': text }, function () {}, function () {});
}

function enqueue(dict, label) {
  sendQueue.push({ dict: dict, label: label });
  pump();
}

function pump() {
  if (sending || sendQueue.length === 0) return;
  sending = true;
  var job = sendQueue.shift();
  Pebble.sendAppMessage(job.dict,
    function () { sending = false; pump(); },
    function (e) {
      console.log('send failed for ' + job.label + ': ' + JSON.stringify(e));
      setTimeout(function () {
        Pebble.sendAppMessage(job.dict,
          function () { sending = false; pump(); },
          function () { sending = false; pump(); });
      }, 400);
    });
}

function fetchJSON(url, cb) {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', url, true);
  xhr.onload = function () {
    if (xhr.status >= 200 && xhr.status < 300) {
      try { cb(null, JSON.parse(xhr.responseText)); }
      catch (e) { cb(e); }
    } else cb(new Error('HTTP ' + xhr.status));
  };
  xhr.onerror = function () { cb(new Error('network')); };
  xhr.send();
}

function fetchImage(url, cb) {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', url, true);
  xhr.responseType = 'arraybuffer';
  xhr.onload = function () {
    if (xhr.status >= 200 && xhr.status < 300) cb(null, xhr.response);
    else cb(new Error('img HTTP ' + xhr.status));
  };
  xhr.onerror = function () { cb(new Error('img network')); };
  xhr.send();
}

function resizeForScroll(rgba, sw, sh) {
  var isPortrait = (sh * 1.0) >= sw * 1.2;
  var tw, th;
  if (isPortrait) {
    tw = Math.min(sw, VIEWPORT_W);
    th = Math.round(sh * tw / sw);
    if (th > MAX_H) { th = MAX_H; tw = Math.round(sw * th / sh); }
  } else {
    th = Math.min(sh, VIEWPORT_H);
    tw = Math.round(sw * th / sh);
    if (tw > MAX_W) { tw = MAX_W; th = Math.round(sh * tw / sw); }
  }

  var canvasW = Math.max(tw, VIEWPORT_W);
  var canvasH = Math.max(th, VIEWPORT_H);
  var offX = (canvasW - tw) >> 1;
  var offY = (canvasH - th) >> 1;

  var out = new Uint8Array(canvasW * canvasH * 4);
  for (var i = 0; i < out.length; i += 4) { out[i]=255; out[i+1]=255; out[i+2]=255; out[i+3]=255; }

  var xR = sw / tw, yR = sh / th;
  for (var y = 0; y < th; y++) {
    var sy = y * yR;
    var sy0 = Math.floor(sy), sy1 = sy0 + 1 < sh ? sy0 + 1 : sh - 1;
    var fy = sy - sy0;
    for (var x = 0; x < tw; x++) {
      var sx = x * xR;
      var sx0 = Math.floor(sx), sx1 = sx0 + 1 < sw ? sx0 + 1 : sw - 1;
      var fx = sx - sx0;
      var i00 = (sy0*sw+sx0)*4, i01 = (sy0*sw+sx1)*4;
      var i10 = (sy1*sw+sx0)*4, i11 = (sy1*sw+sx1)*4;
      var dst = ((y+offY)*canvasW + (x+offX))*4;
      for (var c = 0; c < 3; c++) {
        var top = rgba[i00+c]*(1-fx) + rgba[i01+c]*fx;
        var bot = rgba[i10+c]*(1-fx) + rgba[i11+c]*fx;
        out[dst+c] = (top*(1-fy) + bot*fy) | 0;
      }
    }
  }
  return { data: out, w: canvasW, h: canvasH };
}

function ditherTo1Bit(rgba, w, h) {
  var bpr = pebbleStride(w);
  var packed = new Uint8Array(bpr * h);
  var gray = new Float32Array(w * h);
  for (var i = 0; i < w * h; i++) {
    gray[i] = 0.299*rgba[i*4] + 0.587*rgba[i*4+1] + 0.114*rgba[i*4+2];
  }
  for (var y = 0; y < h; y++) {
    for (var x = 0; x < w; x++) {
      var idx = y*w + x;
      var old = gray[idx];
      var nv = old < 128 ? 0 : 255;
      gray[idx] = nv;
      var err = old - nv;
      if (x+1 < w)               gray[idx+1]   += err * 7/16;
      if (x-1 >= 0 && y+1 < h)   gray[idx+w-1] += err * 3/16;
      if (y+1 < h)               gray[idx+w]   += err * 5/16;
      if (x+1 < w && y+1 < h)    gray[idx+w+1] += err * 1/16;
    }
  }
  for (var y2 = 0; y2 < h; y2++) {
    for (var x2 = 0; x2 < w; x2++) {
      if (gray[y2*w + x2] > 127) {
        packed[y2*bpr + (x2 >> 3)] |= (1 << (x2 & 7));
      }
    }
  }
  return { data: packed, bpr: bpr };
}

function streamComic(num, title, alt, packed, w, h, bpr) {
  var total = Math.ceil(packed.length / CHUNK_SIZE);
  console.log('streaming #' + num + ' (' + packed.length + 'B in ' + total + ' chunks)');
  var safeAlt = (alt || '').slice(0, 240);

  enqueue({
    'MSG_TYPE': 1,
    'COMIC_NUM': num,
    'COMIC_TITLE': title,
    'COMIC_ALT': safeAlt,
    'IMG_WIDTH': w, 'IMG_HEIGHT': h, 'IMG_BPR': bpr,
    'CHUNK_TOTAL': total,
  }, 'meta');

  for (var i = 0; i < total; i++) {
    var start = i * CHUNK_SIZE;
    var end = Math.min(start + CHUNK_SIZE, packed.length);
    var chunk = new Array(end - start);
    for (var j = start; j < end; j++) chunk[j - start] = packed[j];
    enqueue({
      'MSG_TYPE': 2,
      'CHUNK_INDEX': i,
      'CHUNK_DATA': chunk,
    }, 'chunk ' + i);
  }
}

function loadFromMeta(meta) {
  sendStatus('Loading...');
  fetchImage(meta.img, function (err, buf) {
    if (err) { console.log('img err: ' + err); sendStatus('Image fail'); return; }
    try {
      var img = UPNG.decode(buf);
      var rgba = new Uint8Array(UPNG.toRGBA8(img)[0]);
      var resized = resizeForScroll(rgba, img.width, img.height);
      var packed = ditherTo1Bit(resized.data, resized.w, resized.h);
      streamComic(meta.num, meta.title, meta.alt, packed.data, resized.w, resized.h, packed.bpr);
    } catch (e) {
      console.log('decode err: ' + (e && e.message ? e.message : e));
      sendStatus('Decode fail');
    }
  });
}

function loadLatest() {
  sendStatus('Fetching...');
  fetchJSON('https://xkcd.com/info.0.json', function (err, meta) {
    if (err) { sendStatus('Fetch fail'); return; }
    s_max_num = meta.num;
    loadFromMeta(meta);
  });
}

function loadRandom() {
  if (!s_max_num) {                // still need the latest number
    sendStatus('Fetching...');
    fetchJSON('https://xkcd.com/info.0.json', function (err, meta) {
      if (err) { sendStatus('Fetch fail'); return; }
      s_max_num = meta.num;
      loadRandom();
    });
    return;
  }
  // Avoid comic #404 — it's a deliberate 404 page on xkcd.com.
  var n;
  do { n = 1 + Math.floor(Math.random() * s_max_num); } while (n === 404);
  sendStatus('Random #' + n + '...');
  fetchJSON('https://xkcd.com/' + n + '/info.0.json', function (err, meta) {
    if (err) { sendStatus('Fetch fail'); return; }
    loadFromMeta(meta);
  });
}

Pebble.addEventListener('ready', function () {
  console.log('XKCD Reader pkjs ready');
  try {
    var info = Pebble.getActiveWatchInfo && Pebble.getActiveWatchInfo();
    var plat = info && info.platform;
    var cfg = plat && PLATFORM_CONFIG[plat];
    if (cfg) {
      VIEWPORT_W = cfg.vw; VIEWPORT_H = cfg.vh;
      MAX_W = cfg.maxW;    MAX_H = cfg.maxH;
      console.log('platform=' + plat + ' viewport=' + VIEWPORT_W + 'x' + VIEWPORT_H +
                  ' max=' + MAX_W + 'x' + MAX_H);
    }
  } catch (e) { console.log('watchinfo err: ' + e); }
  loadLatest();
});

Pebble.addEventListener('appmessage', function (e) {
  if (e.payload['REQUEST_RANDOM']) {
    console.log('random requested');
    loadRandom();
  } else if (e.payload['REQUEST_REFRESH']) {
    console.log('refresh requested');
    loadLatest();
  }
});

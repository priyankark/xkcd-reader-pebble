/**
 * XKCD Daily — PebbleKit JS
 *
 * Fetches current XKCD comic, decodes the PNG on the phone with UPNG.js,
 * bilinear-fits to 200x180, Floyd-Steinberg dithers to 1-bit, and streams
 * the packed bitmap to the watch in chunks via AppMessage.
 */

var UPNG = require('./upng.js');

var VIEWPORT_W = 200;
var VIEWPORT_H = 180;
var MAX_W = 400;        // wide comics scroll horizontally up to this
var MAX_H = 500;        // tall comics scroll vertically up to this
var CHUNK_SIZE = 512;

// Set to a comic number (e.g. 1313) to force-fetch that one for testing.
var FORCE_COMIC = null;

var sendQueue = [];
var sending = false;

function pebbleStride(w) {
  // Pebble 1-bit bitmaps pad each row to a multiple of 4 bytes.
  var bpr = Math.ceil(w / 8);
  return Math.ceil(bpr / 4) * 4;
}

function sendStatus(text) {
  Pebble.sendAppMessage({ 'STATUS_MSG': text },
    function () {},
    function (e) { console.log('status send failed: ' + JSON.stringify(e)); });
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
    function () {
      sending = false;
      pump();
    },
    function (e) {
      console.log('send failed for ' + job.label + ': ' + JSON.stringify(e));
      setTimeout(function () {
        Pebble.sendAppMessage(job.dict,
          function () { sending = false; pump(); },
          function () { sending = false; pump(); });
      }, 400);
    });
}

function fetchJSON(url, callback) {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', url, true);
  xhr.onload = function () {
    if (xhr.status >= 200 && xhr.status < 300) {
      try { callback(null, JSON.parse(xhr.responseText)); }
      catch (e) { callback(e); }
    } else {
      callback(new Error('HTTP ' + xhr.status));
    }
  };
  xhr.onerror = function () { callback(new Error('network error')); };
  xhr.send();
}

function fetchImage(imgUrl, callback) {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', imgUrl, true);
  xhr.responseType = 'arraybuffer';
  xhr.onload = function () {
    if (xhr.status >= 200 && xhr.status < 300) callback(null, xhr.response);
    else callback(new Error('image HTTP ' + xhr.status));
  };
  xhr.onerror = function () { callback(new Error('image network error')); };
  xhr.send();
}

function resizeForScroll(rgba, sw, sh) {
  // Pick a scroll axis by aspect so the watch only scrolls one way. Tall
  // comics grow vertically (width clamped to the viewport); wide comics
  // grow horizontally (height clamped to the viewport). Never upscale.
  var isPortrait = (sh * 1.0) >= sw * 1.2;
  var tw, th;
  if (isPortrait) {
    tw = Math.min(sw, VIEWPORT_W);
    th = Math.round(sh * tw / sw);
    if (th > MAX_H) {
      th = MAX_H;
      tw = Math.round(sw * th / sh);
    }
  } else {
    th = Math.min(sh, VIEWPORT_H);
    tw = Math.round(sw * th / sh);
    if (tw > MAX_W) {
      tw = MAX_W;
      th = Math.round(sh * tw / sw);
    }
  }

  // Canvas is at least the viewport size; anything smaller in the
  // non-scroll axis is centered and padded with white.
  var canvasW = Math.max(tw, VIEWPORT_W);
  var canvasH = Math.max(th, VIEWPORT_H);
  var offX = (canvasW - tw) >> 1;
  var offY = (canvasH - th) >> 1;

  var out = new Uint8Array(canvasW * canvasH * 4);
  for (var i = 0; i < out.length; i += 4) { out[i] = 255; out[i+1] = 255; out[i+2] = 255; out[i+3] = 255; }

  var xRatio = sw / tw;
  var yRatio = sh / th;
  for (var y = 0; y < th; y++) {
    var sy = y * yRatio;
    var sy0 = Math.floor(sy);
    var sy1 = sy0 + 1 < sh ? sy0 + 1 : sh - 1;
    var fy = sy - sy0;
    for (var x = 0; x < tw; x++) {
      var sx = x * xRatio;
      var sx0 = Math.floor(sx);
      var sx1 = sx0 + 1 < sw ? sx0 + 1 : sw - 1;
      var fx = sx - sx0;
      var i00 = (sy0 * sw + sx0) * 4;
      var i01 = (sy0 * sw + sx1) * 4;
      var i10 = (sy1 * sw + sx0) * 4;
      var i11 = (sy1 * sw + sx1) * 4;
      var dst = ((y + offY) * canvasW + (x + offX)) * 4;
      for (var c = 0; c < 3; c++) {
        var top = rgba[i00+c] * (1-fx) + rgba[i01+c] * fx;
        var bot = rgba[i10+c] * (1-fx) + rgba[i11+c] * fx;
        out[dst+c] = (top * (1-fy) + bot * fy) | 0;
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
    gray[i] = 0.299 * rgba[i * 4] + 0.587 * rgba[i * 4 + 1] + 0.114 * rgba[i * 4 + 2];
  }

  for (var y = 0; y < h; y++) {
    for (var x = 0; x < w; x++) {
      var idx = y * w + x;
      var oldp = gray[idx];
      var newp = oldp < 128 ? 0 : 255;
      gray[idx] = newp;
      var err = oldp - newp;
      if (x + 1 < w)              gray[idx + 1]     += err * 7 / 16;
      if (x - 1 >= 0 && y + 1 < h) gray[idx + w - 1] += err * 3 / 16;
      if (y + 1 < h)              gray[idx + w]     += err * 5 / 16;
      if (x + 1 < w && y + 1 < h) gray[idx + w + 1] += err * 1 / 16;
    }
  }

  for (var y2 = 0; y2 < h; y2++) {
    for (var x2 = 0; x2 < w; x2++) {
      if (gray[y2 * w + x2] > 127) {
        var byteIdx = y2 * bpr + (x2 >> 3);
        packed[byteIdx] |= (1 << (x2 & 7));
      }
    }
  }
  return { data: packed, bpr: bpr };
}

function streamBitmap(num, title, alt, packed, w, h, bpr) {
  var total = Math.ceil(packed.length / CHUNK_SIZE);
  console.log('streaming bitmap ' + packed.length + ' bytes in ' + total + ' chunks');

  // Cap alt text so the meta message stays well under the inbox buffer.
  var safeAlt = (alt || '').slice(0, 240);

  enqueue({
    'MSG_TYPE': 1,
    'COMIC_NUM': num,
    'COMIC_TITLE': title,
    'COMIC_ALT': safeAlt,
    'IMG_WIDTH': w,
    'IMG_HEIGHT': h,
    'IMG_BPR': bpr,
    'CHUNK_TOTAL': total
  }, 'meta');

  for (var i = 0; i < total; i++) {
    var start = i * CHUNK_SIZE;
    var end = Math.min(start + CHUNK_SIZE, packed.length);
    var chunk = new Array(end - start);
    for (var j = start; j < end; j++) chunk[j - start] = packed[j];
    enqueue({
      'MSG_TYPE': 2,
      'CHUNK_INDEX': i,
      'CHUNK_DATA': chunk
    }, 'chunk ' + i);
  }
}

function loadComic() {
  sendStatus('Fetching...');
  var url = FORCE_COMIC
    ? 'https://xkcd.com/' + FORCE_COMIC + '/info.0.json'
    : 'https://xkcd.com/info.0.json';
  fetchJSON(url, function (err, meta) {
    if (err) {
      console.log('meta fetch error: ' + err);
      sendStatus('No comic');
      return;
    }
    console.log('xkcd #' + meta.num + ': ' + meta.title);
    sendStatus('Decoding...');
    fetchImage(meta.img, function (err, buf) {
      if (err) {
        console.log('image fetch error: ' + err);
        sendStatus('Image fail');
        return;
      }
      try {
        var img = UPNG.decode(buf);
        var rgba = new Uint8Array(UPNG.toRGBA8(img)[0]);
        console.log('decoded ' + img.width + 'x' + img.height);
        var resized = resizeForScroll(rgba, img.width, img.height);
        var packed = ditherTo1Bit(resized.data, resized.w, resized.h);
        console.log('canvas ' + resized.w + 'x' + resized.h + ' bpr=' + packed.bpr);
        streamBitmap(meta.num, meta.title, meta.alt,
                     packed.data, resized.w, resized.h, packed.bpr);
      } catch (e) {
        console.log('decode/dither error: ' + (e && e.message ? e.message : e));
        sendStatus('Decode fail');
      }
    });
  });
}

Pebble.addEventListener('ready', function () {
  console.log('XKCD pkjs ready');
  loadComic();
});

Pebble.addEventListener('appmessage', function (e) {
  if (e.payload['REQUEST_REFRESH']) {
    console.log('refresh requested');
    loadComic();
  }
});

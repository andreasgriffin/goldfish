// The firmware in the browser, on a canvas: the landing page's hero ("Plug it in").
//
//   goldfishSim(canvas, { base, onReboot, onFirstFrame }) -> Promise<{ unplug() }>
//
// base is where signer.js, signer.wasm and samples/ live ('sim/' from the landing
// page). The scanner chooses its picture when it opens. The pictures and
// signer.js load when the demo is plugged in.
// unplug() stops the firmware and zeroes all of its memory, as pulling the cable
// does on the board; call goldfishSim again for a fresh start.
window.goldfishSim = (canvas, { base = '', onReboot = () => {}, onFirstFrame } = {}) => {
  const ctx = canvas.getContext('2d');
  let W = 240, H = 320;
  let img = ctx.createImageData(W, H);
  let M;

  // ---- screen: RGB565 framebuffer -> canvas
  function onFlush() {
    if (M._web_width && M._web_height) {
      const nw = M._web_width(), nh = M._web_height();
      if (nw !== W || nh !== H) {
        W = nw; H = nh;
        canvas.width = W; canvas.height = H;
        img = ctx.createImageData(W, H);
      }
    }
    const fb = new Uint16Array(M.HEAPU16.buffer, M._web_framebuffer(), W * H);
    const px = img.data;
    for (let i = 0, j = 0; i < fb.length; i++, j += 4) {
      const c = fb[i];
      px[j] = ((c >> 11) << 3) | (c >> 13);
      px[j + 1] = (((c >> 5) & 0x3f) << 2) | ((c >> 9) & 3);
      px[j + 2] = ((c & 0x1f) << 3) | ((c >> 2) & 7);
      px[j + 3] = 255;
    }
    ctx.putImageData(img, 0, 0);
    if (onFirstFrame) {
      onFirstFrame();
      onFirstFrame = undefined;
    }
  }

  // ---- touch: pointer on the canvas, in screen pixels
  function touch(e, down) {
    if (!M || !M._web_touch) return;
    const r = canvas.getBoundingClientRect();
    const x = Math.max(0, Math.min(W - 1, Math.round((e.clientX - r.left) * W / r.width)));
    const y = Math.max(0, Math.min(H - 1, Math.round((e.clientY - r.top) * H / r.height)));
    M._web_touch(x, y, down ? 1 : 0);
  }
  let pressed = false;
  const off = new AbortController();   // unplug() removes these, so a replug doesn't add a second set
  const on = { signal: off.signal };
  canvas.addEventListener('pointerdown', e => { pressed = true; canvas.setPointerCapture(e.pointerId); touch(e, true); }, on);
  canvas.addEventListener('pointermove', e => { if (pressed) touch(e, true); }, on);
  canvas.addEventListener('pointerup', e => { pressed = false; touch(e, false); }, on);
  canvas.addEventListener('pointercancel', e => { pressed = false; touch(e, false); }, on);

  // ---- camera: one grayscale picture at a time, at most max px on its longer side
  const grab = document.createElement('canvas');
  const gctx = grab.getContext('2d', { willReadFrequently: true });
  function feed(w, h, draw, max = 2000) {
    const s = Math.min(1, max / Math.max(w, h));
    w = Math.round(w * s); h = Math.round(h * s);
    grab.width = w; grab.height = h;
    gctx.fillStyle = '#fff';
    gctx.fillRect(0, 0, w, h);
    draw(w, h);
    const rgba = gctx.getImageData(0, 0, w, h).data;
    const p = M._web_camera_buffer(w, h);
    if (!p) return;
    const gray = new Uint8Array(M.HEAPU8.buffer, p, w * h);
    for (let i = 0, j = 0; i < gray.length; i++, j += 4)
      gray[i] = (rgba[j] * 77 + rgba[j + 1] * 150 + rgba[j + 2] * 29) >> 8;
    M._web_camera_set(w, h);
  }
  // A sample slides in over the desk, as a hand brings a card, so the visitor
  // sees what the camera reads; cut off, it doesn't read yet. Its last frame
  // is the sample alone, at full size; the moving ones are small, which the
  // 240x180 view doesn't miss and a phone can keep up with.
  const SLIDE_MS = 1800;
  let sliding = 0;
  function slide(im, desk) {
    clearTimeout(sliding);
    const start = performance.now();
    const step = () => {
      if (!M) return;
      const t = Math.min(1, (performance.now() - start) / SLIDE_MS), e = 1 - (1 - t) ** 3;
      feed(im.naturalWidth, im.naturalHeight, (w, h) => {
        if (t < 1 && desk) {
          const k = Math.max(w / desk.naturalWidth, h / desk.naturalHeight);
          gctx.drawImage(desk, (w - desk.naturalWidth * k) / 2, (h - desk.naturalHeight * k) / 2,
            desk.naturalWidth * k, desk.naturalHeight * k);
        }
        gctx.drawImage(im, Math.round(w * (1 - e)), 0, w, h);
      }, t < 1 ? 480 : 2000);
      if (t < 1) sliding = setTimeout(step, 40);
    };
    step();
  }
  // A picture that won't load leaves its scan without one, not the demo unstarted.
  async function picture(path) {
    const im = new Image();
    im.src = base + path;
    try { await im.decode(); } catch { return null; }
    return im;
  }
  function unplug() {
    off.abort();
    clearTimeout(sliding);
    if (!M) return;
    M._web_unplug();
    M.HEAPU8.fill(0);
    M = null;
    ctx.clearRect(0, 0, W, H);
  }

  // ---- start: signer.js on demand, then the firmware
  const script = window.Signer ? Promise.resolve() : new Promise((ok, fail) => {
    const s = document.createElement('script');
    s.src = base + 'signer.js';
    s.onload = ok; s.onerror = fail;
    document.head.append(s);
  });
  return Promise.all([
    script,
    picture('samples/handwritten_page_demo.png'),
    picture('samples/mainpsbt_happy_gold_fish_base64.png'),
    picture('samples/multisig_happy_gold_fish_descriptor.png'),
    picture('img/camera_idle.jpg'),
  ]).then(([, seed, transaction, multisig, idle]) => {
    // The options object is the module itself: set M now, main() draws before the promise resolves.
    M = {
      onFlush,
      locateFile: (p) => base + p,
      showSample: (name) => {
        const im = { seed, transaction, multisig, idle }[name];
        if (!im) return;
        if (im === idle) { clearTimeout(sliding); feed(im.naturalWidth, im.naturalHeight, (w, h) => gctx.drawImage(im, 0, 0, w, h)); }
        else slide(im, idle);
      },
      stopSample: () => clearTimeout(sliding),
      onReboot,
    };
    return window.Signer(M);
  }).then(() => ({ unplug })).catch(error => { off.abort(); throw error; });
};

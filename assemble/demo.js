// The 3D assembly demo: board, camera and case going together, on /assemble/.
// Everything is drawn here in code (no model files): sizes and positions
// come from case/parts/board.gcad and case/parts/case.gcad, the small parts on the back of the
// board from Waveshare's product photos. It is a picture of the steps, not a fit check; the
// gcad files stay the source for that. Captions must match the steps on assemble/index.html.
//
// demo-loader.js, which the pages include, supplies three.js through an import map and imports
// this file only when the demo is wanted. mount(host, options) builds the view inside `host` and returns its controls.
import * as THREE from 'three';

// ---- sizes, in mm, in the gcad files' frame: glass front at z = 0, back of the board toward -z,
// USB-C at the -y end. "Back view" x (bx) is what the photos of the back show: bx = -x.
const GW = 37.1, GH = 58.7, GR = 2.6, GLASS = 1.1, DEP = 7.2, PCB = 1.6;
const PW = 35, PH = 48.2, BACK = -DEP;            // the PCB and the z of its back face
const SOX = 14.5, SOY = 21.1, SO_H = 2.8;         // brass standoffs
const HDR_X = 15.24, PIN_END = -(DEP + 8.64);     // pin headers
const CAM_Y = 4.8, CAM_TOP = -10.02, CAM_BASE = -12.32, LENS_Z = -15.92, CAM_W = 6.96;   // the kit's camera, lens toward -z
const FPC_Y = -10.9, FPC_W = 16.5, FPC_D = 4.6;   // camera connector (the flip is its USB-side third)
const SLOT_Z = -8.2, RIBBON_END = 3.4;            // the black strip at the ribbon's end                              // where the ribbon lies in the connector
const CASE_ZB = -(DEP + 9.2 + 1.6), CASE_TOP = -GLASS, WALL = 1.6, CASE_H = 58.8;

const DURATION = 30;
export const STEPS = [
  { at: 0,    title: 'Three parts', text: 'The board, the camera and the printed case. No tools.', short: 'Three parts: a board, a camera, a printed case.' },
  { at: 2.5,  title: 'Turn the board over', text: 'The camera plugs into the long connector on the back.', short: 'Three parts: a board, a camera, a printed case.' },
  { at: 5,    title: 'Open the flip', text: 'Pull the black flip up with your finger.', short: 'Open the flip.' },
  { at: 6.8,  title: 'Slide the ribbon in', text: 'Camera facing up, so the gold contacts face down. It goes in from the side opposite the flip.', short: 'Plug in the camera.' },
  { at: 12.5, title: 'Push the flip down', text: 'That locks the ribbon.', short: 'Close the flip.' },
  { at: 14.8, title: 'Check that it scans', text: 'Plug the board in and scan a QR code before the case goes on.', short: 'Close the flip.' },
  { at: 16.5, title: 'Lower it into the case', text: 'Screen up, USB-C at the end with the opening.', short: 'Press it into the case.' },
  { at: 20.1, title: 'Check the lens', text: 'Before pushing it all the way in, look at the back: the lens should sit in its hole.', short: 'Check the camera is in its hole.' },
  { at: 23.0, title: 'Press softly on the corners', text: 'Never on the screen. Keep all four corners going in evenly, until the glass lies flush with the case.', short: 'Press softly on the corners, never on the screen.' },
  { at: 26.6, title: 'Plug it in', text: 'USB-C power, and the home screen comes up.', short: 'Plug it in. Done.' },
];

const clamp01 = (x) => Math.min(1, Math.max(0, x));
const ease = (a, b, t) => { const x = clamp01((t - a) / (b - a)); return x * x * (3 - 2 * x); };
const lerp = (a, b, k) => a + (b - a) * k;

function rr(w, h, r) {          // rounded rectangle outline, centred
  const s = new THREE.Shape(), x = w / 2, y = h / 2;
  s.moveTo(-x + r, -y); s.lineTo(x - r, -y); s.absarc(x - r, -y + r, r, -Math.PI / 2, 0);
  s.lineTo(x, y - r); s.absarc(x - r, y - r, r, 0, Math.PI / 2);
  s.lineTo(-x + r, y); s.absarc(-x + r, y - r, r, Math.PI / 2, Math.PI);
  s.lineTo(-x, -y + r); s.absarc(-x + r, -y + r, r, Math.PI, 1.5 * Math.PI);
  return s;
}
function slab(shape, z0, z1, mat) {   // a shape in XY, extruded from z0 up to z1
  const m = new THREE.Mesh(new THREE.ExtrudeGeometry(shape, { depth: z1 - z0, bevelEnabled: false, curveSegments: 10 }), mat);
  m.position.z = z0; m.castShadow = true; m.receiveShadow = true;
  return m;
}
function box(w, d, h, mat) {
  const m = new THREE.Mesh(new THREE.BoxGeometry(w, d, h), mat);
  m.castShadow = true; m.receiveShadow = true;
  return m;
}
function cyl(r, h, mat, seg = 28) {   // axis along z
  const g = new THREE.CylinderGeometry(r, r, h, seg); g.rotateX(Math.PI / 2);
  const m = new THREE.Mesh(g, mat); m.castShadow = true; m.receiveShadow = true;
  return m;
}
const std = (color, rough = 0.6, metal = 0, extra = {}) => new THREE.MeshStandardMaterial({ color, roughness: rough, metalness: metal, ...extra });

function canvasTexture(w, h, draw) {
  const c = document.createElement('canvas'); c.width = w; c.height = h;
  draw(c.getContext('2d'), w, h);
  const t = new THREE.CanvasTexture(c); t.colorSpace = THREE.SRGBColorSpace; t.anisotropy = 8;
  return t;
}

// The back of the PCB as the photos show it: solder mask, labels, pads. Drawn in back-view mm.
function pcbTexture() {
  const S = 36;   // px per mm
  return canvasTexture(PW * S, Math.round(PH * S), (g, w, h) => {
    const X = (bx) => (bx + PW / 2) * S, Y = (y) => (PH / 2 - y) * S;
    g.fillStyle = '#1d4f9e'; g.fillRect(0, 0, w, h);
    g.strokeStyle = 'rgba(255,255,255,0.07)'; g.lineWidth = 0.18 * S;   // a hint of traces
    for (let i = 0; i < 22; i++) {
      const y = -20 + i * 1.9;
      g.beginPath(); g.moveTo(X(-13.2), Y(y)); g.lineTo(X(-6 + (i % 5)), Y(y)); g.lineTo(X(-3 + (i % 5)), Y(y - 2.2)); g.stroke();
      g.beginPath(); g.moveTo(X(13.2), Y(y)); g.lineTo(X(6 - (i % 4)), Y(y)); g.lineTo(X(3 - (i % 4)), Y(y + 2.2)); g.stroke();
    }
    g.fillStyle = '#c9a24a';                                          // gold: standoff rings, header pads
    for (const sx of [-1, 1]) for (const sy of [-1, 1]) { g.beginPath(); g.arc(X(sx * SOX), Y(sy * SOY), 2.6 * S, 0, 7); g.fill(); }
    for (const sx of [-1, 1]) for (let i = 0; i < 14; i++) { g.beginPath(); g.arc(X(sx * HDR_X), Y(16.51 - i * 2.54), 0.85 * S, 0, 7); g.fill(); }
    g.fillStyle = '#b9bec4';                                          // tin: connector and chip pads
    for (let i = 0; i < 24; i++) g.fillRect(X(-5.9 + i * 0.5), Y(-13.3), 0.26 * S, 1.3 * S);
    for (let i = 0; i < 8; i++) g.fillRect(X(-3.4 + i), Y(2.9), 0.6 * S, 0.6 * S);
    const text = (s, bx, y, mm, align = 'center', weight = 700) => {
      g.font = `${weight} ${mm * S}px Arial, Helvetica, sans-serif`; g.textAlign = align; g.textBaseline = 'middle';
      g.fillStyle = '#f4f7fb'; g.fillText(s, X(bx), Y(y));
    };
    text('RP2350-Touch-LCD-2', 0, 22.6, 1.55);
    text('240x320 Pixels', 0, 20.9, 1.2);
    ['3V3', 'G', '28', '29', '13', '12', '2', '1', '3', '0', '4', '10', 'G', 'VBAT'].forEach((s, i) => text(s, 13.2, 16.51 - i * 2.54, 1.0, 'right', 600));
    ['', '9', '8', '22', '21', '18', '23', '11', '6', '5', '20', '19', 'G', '5V'].forEach((s, i) => text(s, -13.2, 16.51 - i * 2.54, 1.0, 'left', 600));
    text('BAT', 7.7, 1.8, 1.0); text('−', 5.2, -4.6, 1.5); text('+', 10.2, -4.6, 1.5);
    text('RST', -9.6, -19.3, 0.95); text('BOOT', 9.9, -19.3, 0.95);
    text('PWR', -6.3, -21.6, 0.8); text('CHG', 6.3, -21.6, 0.8);
  });
}

// The ribbon's two faces: marking on the outside, gold contacts on the side that faces the board.
function ribbonTexture(gold) {
  return canvasTexture(256, 512, (g, w, h) => {   // v runs from the camera (top) to the contact end (bottom)
    g.fillStyle = '#d98a2e'; g.fillRect(0, 0, w, h);
    if (gold) {
      g.fillStyle = '#b06f1f'; g.fillRect(0, h * 0.74, w, h * 0.26);
      g.fillStyle = '#f2cf62';
      for (let i = 0; i < 24; i++) g.fillRect(8 + i * 10, h * 0.76, 6, h * 0.24);
    } else {
      g.strokeStyle = 'rgba(120,70,10,0.55)'; g.lineWidth = 2;        // the stiffener's cross-hatch
      g.save(); g.beginPath(); g.rect(0, h * 0.5, w, h * 0.5); g.clip();
      for (let i = -h; i < w + h; i += 14) {
        g.beginPath(); g.moveTo(i, h * 0.5); g.lineTo(i + h * 0.5, h); g.stroke();
        g.beginPath(); g.moveTo(i, h); g.lineTo(i + h * 0.5, h * 0.5); g.stroke();
      }
      g.restore();
      g.fillStyle = '#1b1c20'; g.fillRect(0, h * 0.69, w, h * 0.31);        // the black end strip
      g.fillStyle = '#3a2408'; g.font = '700 30px Arial, Helvetica, sans-serif'; g.textAlign = 'center'; g.textBaseline = 'middle';
      g.save(); g.translate(w / 2, h * 0.27); g.rotate(Math.PI / 2);
      g.fillText('DC-5M21', 0, -34); g.fillText('-5640-B', 0, 0); g.fillText('03-V1', 0, 34);
      g.restore();
    }
  });
}

// The flat ribbon from the camera to the connector. `bend` 0: lying flat off the board; 1: running
// down into the connector. It only bends down past the parts that stand between the card slot and
// the connector (battery socket, regulators): `ahead` is how far it still has to slide, so while
// it slides in, its end stays above them and dips into the slot at the last moment.
function makeRibbon() {
  const Y0 = CAM_Y - CAM_W / 2, Y1 = FPC_Y + FPC_D / 2 - RIBBON_END / 2, N = 28;   // half of the black end goes into the slot
  const halfWidth = (y) => lerp(3.4, 6.25, ease(-4.2, -6.8, y));       // narrow neck, wide contact strip
  const geo = new THREE.BufferGeometry();
  const pos = new Float32Array((N + 1) * 2 * 3), uv = new Float32Array((N + 1) * 2 * 2), idx = [];
  for (let i = 0; i <= N; i++) {
    uv.set([0, 1 - i / N, 1, 1 - i / N], i * 4);
    if (i < N) { const a = i * 2; idx.push(a, a + 1, a + 2, a + 1, a + 3, a + 2); }
  }
  geo.setAttribute('position', new THREE.BufferAttribute(pos, 3));
  geo.setAttribute('uv', new THREE.BufferAttribute(uv, 2));
  geo.setIndex(idx);
  const flatZ = CAM_TOP - 0.05;
  const setBend = (b, ahead = 0) => {
    for (let i = 0; i <= N; i++) {
      const y = lerp(Y0, Y1, i / N), hw = halfWidth(y);
      const z = lerp(flatZ, SLOT_Z, b * ease(-4.4, -8.3, y + ahead));
      pos.set([hw, y, z, -hw, y, z], i * 6);
    }
    geo.attributes.position.needsUpdate = true; geo.computeVertexNormals();
  };
  setBend(0);
  const g = new THREE.Group();
  // the winding above faces +z, toward the board: that face carries the gold contacts, the other the marking
  const out = new THREE.Mesh(geo, std('#ffffff', 0.55, 0, { map: ribbonTexture(false), side: THREE.BackSide }));
  const under = new THREE.Mesh(geo, std('#ffffff', 0.45, 0.1, { map: ribbonTexture(true), side: THREE.FrontSide }));
  out.castShadow = true;
  g.add(out, under);
  return { group: g, setBend };
}

function buildBoard(screenUrl) {
  const g = new THREE.Group();
  const M = {
    glass: std('#0b0d10', 0.12, 0.1), lcd: std('#d8dde1', 0.5, 0.15), pcb: std('#1d4f9e', 0.55),
    brass: std('#d2a850', 0.4, 0.25), yellow: std('#f0d22e', 0.6), pin: std('#d5d9de', 0.4, 0.2),
    chip: std('#17191c', 0.5), steel: std('#c9ced4', 0.4, 0.25), white: std('#f1f1ec', 0.6),
    dark: std('#2a2b30', 0.55), flex: std('#d98a2e', 0.55),
  };
  // front: cover glass, the display under it, then the LCD module and the PCB behind
  g.add(slab(rr(GW, GH, GR), -GLASS, 0, M.glass));
  g.add(slab(rr(PW, PH, 1), -(DEP - PCB), -GLASS, M.lcd));
  g.add(slab(rr(PW, PH, 1), -DEP, -(DEP - PCB), M.pcb));
  const screenMat = new THREE.MeshBasicMaterial({ color: 0x000000 });
  new THREE.TextureLoader().load(screenUrl, (t) => { t.colorSpace = THREE.SRGBColorSpace; screenMat.map = t; screenMat.needsUpdate = true; });
  const screen = new THREE.Mesh(new THREE.PlaneGeometry(30.6, 40.8), screenMat);
  screen.position.set(0, -1.6, 0.06); g.add(screen);

  // back: the printed surface, then the parts on it. part(bx, y, w, d, h): w along x, standing h off the board
  const face = new THREE.Mesh(new THREE.PlaneGeometry(PW, PH), std('#ffffff', 0.5, 0.05, { map: pcbTexture() }));
  face.rotation.y = Math.PI; face.position.z = BACK - 0.06; face.receiveShadow = true; g.add(face);
  const part = (bx, y, w, d, h, mat) => { const m = box(w, d, h, mat); m.position.set(-bx, y, BACK - h / 2); g.add(m); return m; };
  for (const sx of [-1, 1]) for (const sy of [-1, 1]) {
    const s = cyl(1.68, SO_H, M.brass); s.position.set(sx * SOX, sy * SOY, BACK - SO_H / 2); g.add(s);
    const hole = cyl(0.9, 0.3, M.chip); hole.position.set(sx * SOX, sy * SOY, BACK - SO_H); g.add(hole);
  }
  const pinLen = BACK - 2.5 - PIN_END;
  for (const sx of [-1, 1]) for (let i = 0; i < 14; i++) {
    const y = 16.51 - i * 2.54;
    part(sx * HDR_X, y, 2.44, 2.44, 2.5, M.yellow);
    const p = box(0.64, 0.64, pinLen, M.pin); p.position.set(sx * HDR_X, y, PIN_END + pinLen / 2); g.add(p);
  }
  part(0, 14.7, 7, 7, 0.9, M.chip);                 // RP2350
  part(-9.3, 5.0, 5.3, 5.3, 1.9, M.chip);           // flash
  part(-9.3, 5.0, 7.9, 4.2, 0.5, M.pin);            //   and its leads
  part(0.25, 6.3, 11.9, 5.4, 2.8, M.steel);         // microSD slot (the camera rests on it)
  part(7.65, -1.5, 8.1, 4.4, 2.8, M.white);         // battery socket
  part(0, -0.6, 3, 3, 0.9, M.chip);                 // motion sensor
  part(-10.3, -2.0, 3, 2.6, 1.5, M.chip); part(-5.8, -2.0, 3, 2.6, 1.5, M.chip);   // regulators
  part(7.6, 14.9, 3.2, 2.5, 0.8, M.steel);          // crystal
  part(-6.1, 16.6, 1.8, 3.6, 1.1, M.chip); part(7.6, 11.3, 1.6, 2.9, 1.0, M.chip);
  part(-10.7, -8.4, 2.6, 2.6, 1.6, M.dark); part(10.5, -12.5, 2.6, 2.6, 1.6, M.dark);
  part(9.4, -16.1, 3.2, 3.2, 0.9, M.chip);
  for (const [bx, y] of [[-8.3, -16.6], [-11.2, -16.6], [-3.4, -18.4], [4.6, -17.6], [11.6, -9.2], [-12, 1.5], [3.2, 18.6], [-2.4, 19.2], [11.3, 6.5]])
    part(bx, y, 1.6, 0.9, 0.6, std('#b08a5a', 0.6));   // a few capacitors
  // USB-C receptacle: a steel shell with fully rounded ends, open toward the -y edge, the tongue inside
  const usbFront = -21.72 - 7.35 / 2, usbZ = BACK - 1.63;
  const along = (shape, y0, d, mat) => {   // a shape in XZ, run along +y from y0
    const geo = new THREE.ExtrudeGeometry(shape, { depth: d, bevelEnabled: false, curveSegments: 12 }); geo.rotateX(-Math.PI / 2);
    const m = new THREE.Mesh(geo, mat); m.position.set(-0.25, y0, usbZ); m.castShadow = true; m.receiveShadow = true; g.add(m); return m;
  };
  along(rr(8.94, 3.26, 1.63), usbFront, 7.35, M.steel);
  along(rr(8.34, 2.56, 1.28), usbFront - 0.02, 0.6, M.chip);                  // the opening
  along(rr(6.6, 0.7, 0.2), usbFront - 0.04, 0.6, std('#2a2c30', 0.5));      // the tongue
  for (const bx of [-9.45, 9.45]) { part(bx, -22.6, 4.2, 3, 1.6, M.steel); part(bx, -23.5, 2, 1.6, 2.0, M.white); }   // RST, BOOT (the white nub stands proud of the steel, not flush with it)

  // the camera connector: a white body with, on the face toward the camera, the slot with teeth
  // that the ribbon's end goes into; the black flip is the narrow strip on the USB side (a third
  // of the connector). Its USB-side edge swings up, hinged where it meets the white body.
  const bodyD = FPC_D * 2 / 3, flipD = FPC_D - bodyD, faceY = FPC_Y + FPC_D / 2, seamY = faceY - bodyD;
  part(0, faceY - bodyD / 2, FPC_W, bodyD, 2.0, M.white);
  const slot = box(13.2, 0.06, 0.55, M.chip); slot.position.set(0, faceY + 0.02, SLOT_Z); g.add(slot);
  for (let i = 0; i < 25; i++) { const tooth = box(0.2, 0.08, 0.3, M.white); tooth.position.set(-6 + i * 0.5, faceY + 0.03, SLOT_Z + 0.13); g.add(tooth); }
  const flipMat = std('#2a2b30', 0.5, 0, { emissive: '#ff7a2f', emissiveIntensity: 0 });
  const hinge = new THREE.Group(); hinge.position.set(0, seamY, BACK - 1.5);
  const flip = box(FPC_W - 1.6, flipD, 1.5, flipMat); flip.position.set(0, -flipD / 2, 0.75);
  hinge.add(flip); g.add(hinge);

  // where to press the board into the case: a mark on each corner of the glass, shown only for that step
  const markMat = new THREE.MeshBasicMaterial({ color: '#ff7a2f', transparent: true, opacity: 0, depthWrite: false });
  const waveMat = markMat.clone();
  const marks = new THREE.Group(), waves = [];
  for (const sx of [-1, 1]) for (const sy of [-1, 1]) {
    const dot = new THREE.Mesh(new THREE.CircleGeometry(2.3, 32), markMat);
    const wave = new THREE.Mesh(new THREE.RingGeometry(2.5, 3.1, 40), waveMat);
    for (const m of [dot, wave]) m.position.set(sx * (GW / 2 - 4), sy * (GH / 2 - 4), 0.08);
    wave.position.z = 0.1; waves.push(wave); marks.add(dot, wave);
  }
  marks.visible = false; g.add(marks);

  return { group: g, screenMat, hinge, flipMat, marks, markMat, waveMat, waves };
}

function buildCamera() {
  const g = new THREE.Group(), roll = new THREE.Group(), inner = new THREE.Group();
  roll.position.z = CAM_TOP; inner.position.z = -CAM_TOP;       // roll turns it about its own long axis
  g.add(roll); roll.add(inner);
  const black = std('#15161a', 0.45);
  const base = box(CAM_W, CAM_W, CAM_TOP - CAM_BASE, black); base.position.set(0, CAM_Y, (CAM_TOP + CAM_BASE) / 2);
  const barrel = cyl(3, CAM_BASE - LENS_Z, std('#1d1e22', 0.35, 0.2)); barrel.position.set(0, CAM_Y, (CAM_BASE + LENS_Z) / 2);
  const ring = cyl(2.1, 0.06, std('#08090b', 0.2)); ring.position.set(0, CAM_Y, LENS_Z - 0.06);
  const lens = cyl(1.25, 0.06, std('#7a1f2a', 0.08, 0.4)); lens.position.set(0, CAM_Y, LENS_Z - 0.12);
  const ribbon = makeRibbon();
  inner.add(base, barrel, ring, lens, ribbon.group);
  return { group: g, roll, setBend: ribbon.setBend };
}

// The printed case, from case.gcad: floor with the lens hole, walls (thinner beside the pocket the
// LCD and PCB drop into), the USB-C opening, four posts with sockets, and the frame around the camera.
function buildCase() {
  const g = new THREE.Group();
  const mat = std('#ff9a55', 0.62, 0, { side: THREE.DoubleSide });
  const caps = mat.clone(); caps.polygonOffset = true; caps.polygonOffsetFactor = 2; caps.polygonOffsetUnits = 8;
  const add = (m) => { m.material = m.geometry.groups.length > 1 ? [caps, mat] : mat; g.add(m); return m; };
  const outer = () => rr(GW, CASE_H, GR);
  const floor = outer(); const lensHole = new THREE.Path(); lensHole.absarc(0, CAM_Y, 2.5, 0, Math.PI * 2, true); floor.holes.push(lensHole);
  add(slab(floor, CASE_ZB, CASE_ZB + WALL, mat));
  const H = CASE_H / 2, h = H - WALL, USBW = 6.8;
  const ring = (iw) => { const s = outer(); s.holes.push(rr(iw, 2 * h, 1)); return s; };
  const open = (iw) => {            // the same ring, cut through at the USB end
    const p = outer().getPoints(10), w = iw / 2, out = [];
    // start right of the opening on the -y edge, go round the outside, come back along the inside
    let start = p.findIndex((v) => Math.abs(v.y + H) < 1e-6 && v.x >= USBW);
    if (start < 0) start = 0;
    out.push(new THREE.Vector2(USBW, -H));
    for (let i = 0; i < p.length; i++) {
      const v = p[(start + i) % p.length];
      if (Math.abs(v.y + H) < 1e-6 && Math.abs(v.x) < USBW) continue;
      out.push(v);
    }
    out.push(new THREE.Vector2(-USBW, -H), new THREE.Vector2(-USBW, -h), new THREE.Vector2(-w, -h), new THREE.Vector2(-w, h),
             new THREE.Vector2(w, h), new THREE.Vector2(w, -h), new THREE.Vector2(USBW, -h));
    return new THREE.Shape(out);
  };
  const shelf = -(DEP + 0.2), usbB = -(DEP + 1.63 + 4.1), usbT = -(DEP - 2.9), narrow = GW - 2 * WALL, wide = PW + 0.6;
  add(slab(ring(narrow), CASE_ZB + WALL, usbB, mat));
  add(slab(open(narrow), usbB, shelf, mat));
  add(slab(open(wide), shelf, usbT, mat));
  add(slab(ring(wide), usbT, CASE_TOP - 0.05, mat));   // a hair under the glass that comes to rest on it
  for (const sx of [-1, 1]) for (const sy of [-1, 1]) {
    const post = new THREE.Shape(); post.absarc(0, 0, 3, 0, Math.PI * 2);
    const sock = new THREE.Path(); sock.absarc(0, 0, 1.9, 0, Math.PI * 2, true); post.holes.push(sock);
    const top = add(slab(post, -10.5, -7.6, mat)); top.position.x = sx * SOX; top.position.y = sy * SOY;
    const stem = add(cyl(3, 10.5 + CASE_ZB + WALL, mat)); stem.position.set(sx * SOX, sy * SOY, (CASE_ZB + WALL - 10.5) / 2);
  }
  const frame = rr(11, 11, 1); frame.holes.push(rr(9, 9, 0.3));
  const f = add(slab(frame, CASE_ZB + WALL, CASE_ZB + WALL + 2, mat)); f.position.y = CAM_Y;
  return g;
}

function buildCable() {
  const g = new THREE.Group(), ink = std('#1b2a33', 0.55);
  const tip = box(8.3, 6.5, 2.4, std('#c9ced4', 0.4, 0.25)); tip.position.y = -3.25;
  const grip = box(11, 15, 6, ink); grip.position.y = -14;
  const relief = new THREE.Mesh(new THREE.CylinderGeometry(1.7, 2.6, 9, 20), ink); relief.position.y = -26;
  const wire = new THREE.Mesh(new THREE.CylinderGeometry(1.7, 1.7, 400, 16), ink); wire.position.y = -230;
  for (const m of [relief, wire]) m.castShadow = true;
  g.add(tip, grip, relief, wire);
  return g;
}

const CSS = `
.asm { position: relative; border-radius: 20px; overflow: hidden; background: #EDF2F4; color: #14222B; }
.asm canvas { display: block; width: 100%; height: 100%; touch-action: pan-y; cursor: pointer; }
.asm-cap { position: absolute; left: 0; right: 0; top: 0; padding: 18px 22px 34px; pointer-events: none; background: linear-gradient(#EDF2F4 55%, rgba(237,242,244,0)); }
.asm-cap b { display: block; font-size: 20px; font-weight: 700; letter-spacing: -0.01em; color: #14222B; }
.asm-cap span { display: block; font-size: 15px; color: #5A6B75; max-width: 46ch; margin-top: 2px; }
.asm-cap i { font-style: normal; color: #C2501A; font-weight: 600; font-size: 13px; letter-spacing: .04em; text-transform: uppercase; }
.asm-bar { position: absolute; left: 0; right: 0; bottom: 0; display: flex; align-items: center; gap: 12px; padding: 12px 16px; }
.asm-bar button { flex: none; height: 40px; min-width: 40px; padding: 0 14px; border: 0; border-radius: 10px; background: #14222B; color: #fff; font: 600 15px/1 inherit; font-family: inherit; cursor: pointer; }
.asm-bar input[type=range] { flex: 1; min-width: 0; accent-color: #C2501A; height: 40px; margin: 0; }
.asm-dots { display: flex; gap: 6px; }
.asm-dots button { min-width: 32px; width: 32px; height: 32px; padding: 0; border-radius: 50%; background: #fff; color: #5A6B75; font-size: 14px; }
.asm-dots button[aria-current] { background: #C2501A; color: #fff; }
@media (max-width: 640px) { .asm-dots { display: none; } .asm-cap { padding: 14px 16px; } .asm-cap b { font-size: 18px; } }
`;

export function mount(host, opts = {}) {
  const full = opts.captions !== 'short';
  const rate = opts.rate || 1;
  const screenUrl = opts.screen || new URL('../img/screens/1_home.png', import.meta.url).href;
  if (!document.getElementById('asm-css')) {
    const s = document.createElement('style'); s.id = 'asm-css'; s.textContent = CSS; document.head.append(s);
  }

  // ---- scene
  const scene = new THREE.Scene();
  scene.background = new THREE.Color('#EDF2F4');
  scene.add(new THREE.HemisphereLight('#ffffff', '#b8c4ca', 1.9));
  const sun = new THREE.DirectionalLight('#ffffff', 2.3);
  sun.position.set(-60, -90, 170); sun.castShadow = true;
  sun.shadow.mapSize.set(2048, 2048); sun.shadow.bias = -0.002; sun.shadow.normalBias = 0.6;
  Object.assign(sun.shadow.camera, { left: -90, right: 90, top: 90, bottom: -90, near: 20, far: 400 });
  const fill = new THREE.DirectionalLight('#ffffff', 0.7); fill.position.set(90, 40, 80);
  scene.add(sun, fill);
  const ground = new THREE.Mesh(new THREE.PlaneGeometry(900, 900), new THREE.ShadowMaterial({ opacity: 0.16 }));
  ground.receiveShadow = true; scene.add(ground);

  const board = buildBoard(screenUrl), cam = buildCamera(), caseG = buildCase(), cable = buildCable();
  scene.add(board.group, cam.group, caseG, cable);

  const view = new THREE.PerspectiveCamera(30, 16 / 9, 20, 900);   // a tight depth range, so close surfaces stay apart
  view.up.set(0, 0, 1);
  const renderer = new THREE.WebGLRenderer({ antialias: true });
  renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
  renderer.shadowMap.enabled = true; renderer.shadowMap.type = THREE.PCFSoftShadowMap;
  renderer.domElement.setAttribute('role', 'img');
  renderer.domElement.setAttribute('aria-label', '3D animation: the camera is plugged into the back of the board, then the board is pressed into the printed case by the corners of its glass');

  // ---- the timeline: everything on screen is a function of t (seconds)
  // Laid out left to right as the caption names them: board, camera, case. The board turns over where it lies.
  const B0 = new THREE.Vector3(0, 0, -PIN_END), C0 = new THREE.Vector3(40, -2, CAM_TOP - 0.05);
  const K0 = new THREE.Vector3(88, 4, -CASE_ZB), KAWAY = new THREE.Vector3(250, 80, -CASE_ZB), HOME = new THREE.Vector3(0, 0, -CASE_ZB);
  const PLUG = new THREE.Vector3(-0.25, -PH / 2 - 1.3 + 6, -CASE_ZB + BACK - 1.63);   // the plug's tip, pushed home
  const UP = new THREE.Quaternion().setFromAxisAngle(new THREE.Vector3(0, 1, 0), Math.PI);   // back of the board up
  // where the scripted camera stands: [time, position, target]
  const SHOTS = [
    [0,    [42, -190, 150], [42, 2, 6]],
    [2.4,  [42, -190, 150], [42, 2, 6]],
    [4.6,  [-8, -112, 96],  [0, -1, 6]],
    [5.4,  [-30, -66, 50],  [0, -7, 8]],      // the flip, from the USB end
    [6.8,  [-30, -66, 50],  [0, -7, 8]],
    [8.0,  [-52, -84, 70],  [2, -3, 13]],     // the board has turned: the slot faces us
    [10.9, [-52, -84, 70],  [2, -3, 13]],
    [11.5, [-56, -14, 50],  [0, 3, 9]],       // from the side, close on the ribbon going into the slot
    [12.6, [-56, -14, 50],  [0, 3, 9]],
    [13.6, [-30, -66, 50],  [0, -7, 8]],      // turned back: the flip again
    [14.7, [-30, -66, 50],  [0, -7, 8]],
    [15.4, [26, -92, 70],   [0, 0, 8]],
    [16.6, [26, -92, 70],   [0, 0, 8]],
    [18.2, [70, -128, 92],  [0, 0, 22]],
    [20.1, [58, -118, 84],  [0, 0, 12]],
    [21.1, [12, -142, 126], [0, 0, 42]],      // turned over in the hand: the lens in its hole
    [22.2, [12, -142, 126], [0, 0, 42]],
    [23.2, [34, -92, 140],  [0, 9, 10]],      // from higher up: all four corners of the glass
    [26.4, [34, -92, 140],  [0, 9, 10]],
    [27.2, [50, -128, 104], [0, -10, 5]],
    [30,   [50, -128, 104], [0, -10, 5]],
  ].map(([t, p, q]) => { const at = new THREE.Vector3(...q); return [t, new THREE.Vector3(...p).sub(at).multiplyScalar(1.07).add(at), at]; });
  const orbit = { yaw: 0, pitch: 0, held: false };
  const vp = new THREE.Vector3(), vt = new THREE.Vector3(), off = new THREE.Vector3(), tmpV = new THREE.Vector3(), tmpQ = new THREE.Quaternion();
  const AXIS_X = new THREE.Vector3(1, 0, 0), PIVOT = new THREE.Vector3(0, 0, 9);

  function pose(t) {
    // the board: lying screen up, turned over where it lies, later turned back and lowered into the case.
    // While its back is up it also turns round once, so the slot the ribbon goes into faces us.
    const turn = ease(2.6, 4.8, t), rise = ease(16.7, 17.7, t), back = ease(17.0, 18.4, t), lower = ease(18.5, 20.0, t), press = ease(24.4, 25.9, t);
    const g = board.group;
    g.position.set(0, 0, lerp(B0.z, 0, turn) + 30 * Math.sin(Math.PI * turn));
    if (t > 16.7) g.position.z = lerp(0, -CASE_ZB + 30, rise) - lerp(0, 27.5, lower) - lerp(0, 2.5, press);
    g.rotation.set(0, Math.PI * (turn - back), Math.PI * (ease(6.8, 8.0, t) - ease(12.5, 13.6, t)));

    // the case waits out of the close-ups' way and slides in under the board while it turns back
    if (t < 10) caseG.position.lerpVectors(K0, KAWAY, ease(2.8, 4.6, t));
    else caseG.position.lerpVectors(KAWAY, HOME, ease(16.6, 18.2, t));

    // before the last push, board and case are turned over together for a look at the lens in its hole
    const look = ease(20.2, 21.1, t) - ease(22.2, 23.1, t);
    caseG.quaternion.identity();
    if (look > 0) {
      tmpQ.setFromAxisAngle(AXIS_X, -2.1 * look);
      for (const o of [g, caseG]) {
        o.position.sub(PIVOT).applyQuaternion(tmpQ).add(PIVOT); o.position.z += 34 * look;
        o.quaternion.premultiply(tmpQ);
      }
    }

    // the corners of the glass glow while they are where to press, a ring closing in on each
    const glow = ease(23.2, 23.6, t) - ease(26.0, 26.4, t);
    board.marks.visible = glow > 0;
    if (glow > 0) {
      const beat = (t * 1.1) % 1;
      board.markMat.opacity = glow * 0.9;
      board.waveMat.opacity = glow * Math.sin(Math.PI * beat);
      for (const w of board.waves) w.scale.setScalar(lerp(1.9, 1, beat));
    }

    // the flip opens, and closes once the ribbon is in; it glows while it is the thing to touch
    const openK = ease(5.5, 6.5, t) - ease(13.7, 14.5, t);
    board.hinge.rotation.x = openK * Math.PI / 2;
    const touching = (t > 5.1 && t < 6.7) || (t > 13.5 && t < 14.7);
    board.flipMat.emissiveIntensity = touching ? 0.6 + 0.35 * Math.sin(t * 9) : 0;

    // the camera: on the table, lifted in an arc over the pins to above the board (rolled once to show
    // the gold contacts), then down and into the slot, and from then on it moves with the board
    const fly = ease(8.0, 9.2, t), show = ease(9.2, 9.8, t) - ease(10.4, 11.0, t), down = ease(10.9, 11.5, t), slide = ease(11.4, 12.3, t);
    off.set(0, lerp(8, 0, slide), lerp(lerp(-12, -0.7, down), 0, ease(12.0, 12.3, t)));   // slides in just clear of the parts, then settles
    tmpV.copy(off).applyQuaternion(g.quaternion).add(g.position);
    cam.group.position.lerpVectors(C0, tmpV, fly);
    cam.group.position.z += 14 * Math.sin(Math.PI * fly);
    cam.group.quaternion.copy(UP).slerp(g.quaternion, fly);
    cam.roll.rotation.y = -show * Math.PI * 0.72;   // toward the viewer, so the gold side is seen
    cam.setBend(down, off.y);

    // last: the cable goes in and the screen, off until now, comes on
    cable.visible = t > 26.4;
    cable.position.copy(PLUG); cable.position.y -= lerp(90, 0, ease(26.7, 28.0, t));
    board.screenMat.color.setScalar(ease(28.4, 29.1, t));

    // the view
    let i = 0; while (i < SHOTS.length - 2 && t >= SHOTS[i + 1][0]) i++;
    const [ta, pa, qa] = SHOTS[i], [tb, pb, qb] = SHOTS[i + 1], k = ease(ta, tb, t);
    vp.lerpVectors(pa, pb, k); vt.lerpVectors(qa, qb, k);
    off.subVectors(vp, vt);
    const r = off.length(), az = Math.atan2(off.y, off.x) + orbit.yaw;
    const el = Math.min(1.5, Math.max(0.04, Math.asin(off.z / r) + orbit.pitch));
    view.position.set(vt.x + r * Math.cos(el) * Math.cos(az), vt.y + r * Math.cos(el) * Math.sin(az), vt.z + r * Math.sin(el));
    view.lookAt(vt);
  }

  // ---- page furniture: caption, play button, scrubber, step buttons
  host.classList.add('asm');
  const cap = document.createElement('div'); cap.className = 'asm-cap'; cap.setAttribute('aria-live', 'polite');
  const bar = document.createElement('div'); bar.className = 'asm-bar';
  const playBtn = document.createElement('button'); playBtn.type = 'button';
  const range = Object.assign(document.createElement('input'), { type: 'range', min: 0, max: DURATION, step: 0.01, value: 0 });
  range.setAttribute('aria-label', 'Position in the assembly demo');
  const dots = document.createElement('div'); dots.className = 'asm-dots';
  const dotBtns = STEPS.map((s, i) => {
    const b = document.createElement('button'); b.type = 'button'; b.textContent = i + 1; b.title = s.title;
    b.setAttribute('aria-label', `Step ${i + 1}: ${s.title}`);
    b.addEventListener('click', () => { seek(s.at + 0.01); play(); });
    dots.append(b); return b;
  });
  bar.append(playBtn, range); if (full) bar.append(dots);
  host.replaceChildren(renderer.domElement, cap, bar);

  let t = 0, playing = false, visible = true, last = 0, shown = -1, dirty = true;
  function caption() {
    let i = 0; while (i < STEPS.length - 1 && t >= STEPS[i + 1].at) i++;
    const key = full ? i : STEPS[i].short;
    if (key === shown) return;
    shown = key;
    cap.innerHTML = full ? `<i>Step ${i + 1} of ${STEPS.length}</i><b></b><span></span>` : '<b></b>';
    cap.querySelector('b').textContent = full ? STEPS[i].title : STEPS[i].short;
    if (full) cap.querySelector('span').textContent = STEPS[i].text;
    dotBtns.forEach((b, n) => n === i ? b.setAttribute('aria-current', 'step') : b.removeAttribute('aria-current'));
  }
  function label() {
    const done = t >= DURATION;
    playBtn.textContent = playing ? 'Pause' : done ? 'Replay' : 'Play';
  }
  function frame(now) {
    if (playing) {
      t = Math.min(DURATION, t + Math.min(0.1, (now - last) / 1000) * rate);
      if (t >= DURATION) { playing = false; label(); }
      range.value = t; dirty = true;
    }
    last = now;
    if (!orbit.held && (orbit.yaw || orbit.pitch)) {      // let go: drift back to the scripted view
      orbit.yaw *= 0.92; orbit.pitch *= 0.92;
      if (Math.abs(orbit.yaw) + Math.abs(orbit.pitch) < 0.002) orbit.yaw = orbit.pitch = 0;
      dirty = true;
    }
    if (dirty) { pose(t); caption(); renderer.render(scene, view); dirty = false; }
  }
  const loop = () => renderer.setAnimationLoop(visible ? frame : null);
  function play() { if (t >= DURATION) t = 0; playing = true; last = performance.now(); label(); }
  function pause() { playing = false; label(); }
  function seek(to) { t = Math.min(DURATION, Math.max(0, to)); range.value = t; dirty = true; label(); }
  playBtn.addEventListener('click', () => (playing ? pause() : play()));
  range.addEventListener('input', () => { pause(); seek(+range.value); });

  // drag to look around (the view eases back when let go); a click or tap that didn't drag plays or pauses
  const el = renderer.domElement; let px = 0, py = 0, moved = 0;
  el.addEventListener('pointerdown', (e) => { orbit.held = true; moved = 0; px = e.clientX; py = e.clientY; el.setPointerCapture(e.pointerId); });
  el.addEventListener('pointermove', (e) => {
    if (!orbit.held) return;
    moved += Math.abs(e.clientX - px) + Math.abs(e.clientY - py);
    orbit.yaw -= (e.clientX - px) * 0.008; orbit.pitch += (e.clientY - py) * 0.006; px = e.clientX; py = e.clientY; dirty = true;
  });
  el.addEventListener('pointerup', () => { if (orbit.held && moved < 6) (playing ? pause() : play()); orbit.held = false; });
  el.addEventListener('pointercancel', () => { orbit.held = false; });

  const size = () => {
    const w = host.clientWidth, h = host.clientHeight; if (!w || !h) return;
    renderer.setSize(w, h, false);
    view.aspect = w / h; view.fov = w / h < 1 ? 46 : w / h < 1.4 ? 36 : 30;
    view.setViewOffset(w, h, 0, -h * (full ? 0.04 : 0), w, h);   // the picture sits a little low, clear of the caption
    view.updateProjectionMatrix();
    dirty = true;
  };
  size(); new ResizeObserver(size).observe(host);
  // draw only while on screen; when it first scrolls into view, start playing if asked to
  let started = false;
  new IntersectionObserver(([e]) => {
    visible = e.isIntersecting; loop();
    if (visible && !started && opts.autoplay && e.intersectionRatio > 0.5) { started = true; play(); }
    if (!visible && playing) pause();
  }, { threshold: [0, 0.55] }).observe(host);
  label(); loop();
  return { play, pause, seek, duration: DURATION, render: () => { pose(t); caption(); renderer.render(scene, view); } };
}

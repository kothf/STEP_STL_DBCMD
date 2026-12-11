#!/usr/bin/env node
/**
 * Persistent OpenCascade (occt-import-js) worker for Double Commander WLX STEP/STL plugin.
 *
 * Protocol (line-delimited JSON over stdin -> stdout):
 *   Request:  {"id":1,"input":"/path/to/part.step","output":"/path/to/cache.mesh"}
 *   Response: {"id":1,"ok":true,"parts":1,"verts":372,"tris":391,"edges":120}
 *          or {"id":1,"ok":false,"error":"..."}
 */
"use strict";

const fs = require("fs");
const path = require("path");
const readline = require("readline");

const occtJsPath = path.join(__dirname, "occt", "occt-import-js.js");
let occtPromise = null;

function getOcct() {
  if (!occtPromise) {
    // Silence any stray console.log inside WASM loader so stdout stays pure protocol JSON
    const origLog = console.log;
    console.log = (...args) => process.stderr.write(args.join(" ") + "\n");
    const occtimportjs = require(occtJsPath);
    occtPromise = occtimportjs({
      locateFile(file) {
        if (file.endsWith(".wasm")) {
          return path.join(__dirname, "occt", "occt-import-js.wasm");
        }
        return file;
      },
    }).finally(() => {
      console.log = origLog;
    });
  }
  return occtPromise;
}

function clampByte(v) {
  const n = Math.round(v * 255);
  return n < 0 ? 0 : n > 255 ? 255 : n;
}

function packColor(rgb, fallback) {
  if (Array.isArray(rgb) && rgb.length >= 3 && Number.isFinite(rgb[0])) {
    const r = clampByte(rgb[0]);
    const g = clampByte(rgb[1]);
    const b = clampByte(rgb[2]);
    return (0xff000000 | (r << 16) | (g << 8) | b) >>> 0;
  }
  return fallback >>> 0;
}

function convertStepToMeshFile(occt, inputPath, outputPath) {
  const fileBuf = fs.readFileSync(inputPath);
  const ext = path.extname(inputPath).toLowerCase();
  const params = {
    linearUnit: "millimeter",
    linearDeflectionType: "bounding_box_ratio",
    linearDeflection: 0.0018,
    angularDeflection: 0.4,
  };

  let res;
  const origLog = console.log;
  console.log = () => {};
  try {
    const u8 = new Uint8Array(fileBuf.buffer, fileBuf.byteOffset, fileBuf.byteLength);
    if (ext === ".igs" || ext === ".iges") {
      res = occt.ReadIgesFile(u8, params);
    } else if (ext === ".brep" || ext === ".brp") {
      res = occt.ReadBrepFile(u8, params);
    } else {
      res = occt.ReadStepFile(u8, params);
    }
  } finally {
    console.log = origLog;
  }

  if (!res || !res.success || !Array.isArray(res.meshes) || res.meshes.length === 0) {
    throw new Error("OpenCascade could not extract any solid/surface geometry from STEP file.");
  }

  let totalVerts = 0;
  let totalTris = 0;
  for (const m of res.meshes) {
    if (!m.attributes || !m.attributes.position || !m.index) continue;
    const vc = (m.attributes.position.array.length / 3) | 0;
    const tc = (m.index.array.length / 3) | 0;
    if (vc === 0 || tc === 0) continue;
    totalVerts += vc;
    totalTris += tc;
  }
  if (totalVerts === 0 || totalTris === 0) {
    throw new Error("STEP file contains no triangulatable geometry.");
  }

  const positions = new Float32Array(totalVerts * 3);
  const normals = new Float32Array(totalVerts * 3);
  const indices = new Uint32Array(totalTris * 3);
  const triColors = new Uint32Array(totalTris);
  const triFaceIds = new Int32Array(totalTris);

  let minX = Infinity, minY = Infinity, minZ = Infinity;
  let maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;

  const DEFAULT_COLOR = 0xffb0becd; // sleek steel CAD grey-blue
  let vBase = 0;
  let tBase = 0;
  let globalFaceCounter = 1;
  let validMeshCount = 0;

  for (let mi = 0; mi < res.meshes.length; mi++) {
    const m = res.meshes[mi];
    if (!m.attributes || !m.attributes.position || !m.index) continue;
    const posArr = m.attributes.position.array;
    const nrmArr = m.attributes.normal ? m.attributes.normal.array : null;
    const idxArr = m.index.array;
    const vCount = (posArr.length / 3) | 0;
    const tCount = (idxArr.length / 3) | 0;
    if (vCount === 0 || tCount === 0) continue;
    validMeshCount++;

    for (let i = 0; i < vCount * 3; i += 3) {
      const x = posArr[i];
      const y = posArr[i + 1];
      const z = posArr[i + 2];
      positions[(vBase * 3) + i] = x;
      positions[(vBase * 3) + i + 1] = y;
      positions[(vBase * 3) + i + 2] = z;
      if (x < minX) minX = x;
      if (y < minY) minY = y;
      if (z < minZ) minZ = z;
      if (x > maxX) maxX = x;
      if (y > maxY) maxY = y;
      if (z > maxZ) maxZ = z;
    }

    if (nrmArr && nrmArr.length === vCount * 3) {
      for (let i = 0; i < vCount * 3; i++) {
        normals[(vBase * 3) + i] = nrmArr[i];
      }
    } else {
      // Compute smooth/geometric normals for this mesh
      for (let t = 0; t < tCount; t++) {
        const i0 = idxArr[t * 3];
        const i1 = idxArr[t * 3 + 1];
        const i2 = idxArr[t * 3 + 2];
        const ax = posArr[i1 * 3] - posArr[i0 * 3];
        const ay = posArr[i1 * 3 + 1] - posArr[i0 * 3 + 1];
        const az = posArr[i1 * 3 + 2] - posArr[i0 * 3 + 2];
        const bx = posArr[i2 * 3] - posArr[i0 * 3];
        const by = posArr[i2 * 3 + 1] - posArr[i0 * 3 + 1];
        const bz = posArr[i2 * 3 + 2] - posArr[i0 * 3 + 2];
        const nx = ay * bz - az * by;
        const ny = az * bx - ax * bz;
        const nz = ax * by - ay * bx;
        for (const iv of [i0, i1, i2]) {
          normals[(vBase + iv) * 3] += nx;
          normals[(vBase + iv) * 3 + 1] += ny;
          normals[(vBase + iv) * 3 + 2] += nz;
        }
      }
      for (let v = 0; v < vCount; v++) {
        const o = (vBase + v) * 3;
        const l = Math.hypot(normals[o], normals[o + 1], normals[o + 2]) || 1;
        normals[o] /= l;
        normals[o + 1] /= l;
        normals[o + 2] /= l;
      }
    }

    const meshColor = packColor(m.color, DEFAULT_COLOR);
    for (let t = 0; t < tCount; t++) {
      indices[(tBase + t) * 3] = vBase + idxArr[t * 3];
      indices[(tBase + t) * 3 + 1] = vBase + idxArr[t * 3 + 1];
      indices[(tBase + t) * 3 + 2] = vBase + idxArr[t * 3 + 2];
      triColors[tBase + t] = meshColor;
      triFaceIds[tBase + t] = globalFaceCounter;
    }

    if (Array.isArray(m.brep_faces) && m.brep_faces.length > 0) {
      for (let fi = 0; fi < m.brep_faces.length; fi++) {
        const bf = m.brep_faces[fi];
        const faceId = ++globalFaceCounter;
        const faceColor = bf.color ? packColor(bf.color, meshColor) : meshColor;
        const first = Math.max(0, bf.first | 0);
        const last = Math.min(tCount - 1, bf.last | 0);
        for (let t = first; t <= last; t++) {
          triFaceIds[tBase + t] = faceId;
          triColors[tBase + t] = faceColor;
        }
      }
    } else {
      globalFaceCounter++;
    }

    vBase += vCount;
    tBase += tCount;
  }

  // Extract true topological B-Rep edges (and sharp edges) by canonicalizing vertex positions
  const diag = Math.hypot(maxX - minX, maxY - minY, maxZ - minZ) || 1.0;
  const invCell = 200000.0 / diag;
  const canonId = new Uint32Array(totalVerts);
  const posMap = new Map();
  let nextCanon = 1;
  for (let v = 0; v < totalVerts; v++) {
    const qx = Math.round((positions[v * 3] - minX) * invCell);
    const qy = Math.round((positions[v * 3 + 1] - minY) * invCell);
    const qz = Math.round((positions[v * 3 + 2] - minZ) * invCell);
    // Pack 3x 20-bit integers into a JS safe integer (<= 53 bits? 3*18 = 54, use string or BigInt? Actually 200000 fits in 18 bits: 3*17=51 bits if 130000!)
    const key = `${qx},${qy},${qz}`;
    let cid = posMap.get(key);
    if (cid === undefined) {
      cid = nextCanon++;
      posMap.set(key, cid);
    }
    canonId[v] = cid;
  }

  // Map canonical undirected edge -> packed first-seen faceId (or -1 if already emitted)
  // Using BigInt or numeric multiplier: nextCanon <= totalVerts + 1 <= ~2M, so cidA * 4194304 + cidB fits in 44-bit IEEE754 safe integer!
  // Compute per-triangle unit normals for crease fallback when brep_faces are absent
  const triNormals = new Float32Array(totalTris * 3);
  for (let t = 0; t < totalTris; t++) {
    const i0 = indices[t * 3] * 3;
    const i1 = indices[t * 3 + 1] * 3;
    const i2 = indices[t * 3 + 2] * 3;
    const ax = positions[i1] - positions[i0];
    const ay = positions[i1 + 1] - positions[i0 + 1];
    const az = positions[i1 + 2] - positions[i0 + 2];
    const bx = positions[i2] - positions[i0];
    const by = positions[i2 + 1] - positions[i0 + 1];
    const bz = positions[i2 + 2] - positions[i0 + 2];
    let nx = ay * bz - az * by;
    let ny = az * bx - ax * bz;
    let nz = ax * by - ay * bx;
    const len = Math.hypot(nx, ny, nz) || 1.0;
    triNormals[t * 3] = nx / len;
    triNormals[t * 3 + 1] = ny / len;
    triNormals[t * 3 + 2] = nz / len;
  }

  const MULT = Math.max(nextCanon + 1, 2);
  const edgeFace = new Map();
  const edgeTri = new Map();
  const edgeRepV = new Map();
  const sharpEdges = [];
  const COS_CREASE = Math.cos((35.0 * Math.PI) / 180.0);

  for (let t = 0; t < totalTris; t++) {
    const fId = triFaceIds[t];
    const v0 = indices[t * 3];
    const v1 = indices[t * 3 + 1];
    const v2 = indices[t * 3 + 2];
    const verts = [v0, v1, v2];
    for (let e = 0; e < 3; e++) {
      const va = verts[e];
      const vb = verts[(e + 1) % 3];
      const ca = canonId[va];
      const cb = canonId[vb];
      if (ca === cb) continue;
      const lo = ca < cb ? ca : cb;
      const hi = ca < cb ? cb : ca;
      const eKey = lo * MULT + hi;
      const prevFace = edgeFace.get(eKey);
      if (prevFace === undefined) {
        edgeFace.set(eKey, fId);
        edgeTri.set(eKey, t);
        edgeRepV.set(eKey, [va, vb]);
      } else if (prevFace !== -1) {
        if (prevFace > 0 && prevFace !== fId) {
          // Shared between two distinct B-Rep faces -> true CAD topological edge!
          sharpEdges.push(va, vb);
          edgeFace.set(eKey, -1);
        } else {
          // Same faceId: check if sharp geometric crease (> 35 deg)
          const pt = edgeTri.get(eKey);
          const dot =
            triNormals[pt * 3] * triNormals[t * 3] +
            triNormals[pt * 3 + 1] * triNormals[t * 3 + 1] +
            triNormals[pt * 3 + 2] * triNormals[t * 3 + 2];
          if (dot < COS_CREASE) {
            sharpEdges.push(va, vb);
            edgeFace.set(eKey, -1);
          } else {
            edgeFace.set(eKey, -2);
          }
        }
      }
    }
  }

  // Also add open boundary edges (seen only once in open surface models)
  for (const [eKey, state] of edgeFace.entries()) {
    if (state > 0) {
      const rep = edgeRepV.get(eKey);
      sharpEdges.push(rep[0], rep[1]);
    }
  }

  const edgeCount = (sharpEdges.length / 2) | 0;
  const edgeArray = new Uint32Array(sharpEdges);

  // Write WLX3DM02 binary file atomically
  const header = Buffer.alloc(64, 0);
  header.write("WLX3DM02", 0, 8, "ascii");
  header.writeUInt32LE(3, 8); // 3 = STEP_OCCT
  header.writeUInt32LE(validMeshCount, 12);
  header.writeUInt32LE(totalVerts, 16);
  header.writeUInt32LE(totalTris, 20);
  header.writeUInt32LE(edgeCount, 24);
  header.writeFloatLE(minX, 28);
  header.writeFloatLE(minY, 32);
  header.writeFloatLE(minZ, 36);
  header.writeFloatLE(maxX, 40);
  header.writeFloatLE(maxY, 44);
  header.writeFloatLE(maxZ, 48);

  const tmpPath = outputPath + ".tmp." + process.pid;
  const fd = fs.openSync(tmpPath, "w");
  try {
    fs.writeSync(fd, header);
    fs.writeSync(fd, Buffer.from(positions.buffer, positions.byteOffset, positions.byteLength));
    fs.writeSync(fd, Buffer.from(normals.buffer, normals.byteOffset, normals.byteLength));
    fs.writeSync(fd, Buffer.from(indices.buffer, indices.byteOffset, indices.byteLength));
    fs.writeSync(fd, Buffer.from(triColors.buffer, triColors.byteOffset, triColors.byteLength));
    if (edgeArray.byteLength > 0) {
      fs.writeSync(fd, Buffer.from(edgeArray.buffer, edgeArray.byteOffset, edgeArray.byteLength));
    }
  } finally {
    fs.closeSync(fd);
  }
  fs.renameSync(tmpPath, outputPath);

  return {
    parts: validMeshCount,
    verts: totalVerts,
    tris: totalTris,
    edges: edgeCount,
  };
}

const rl = readline.createInterface({
  input: process.stdin,
  crlfDelay: Infinity,
});

rl.on("line", async (line) => {
  const trimmed = line.trim();
  if (!trimmed) return;
  let req;
  try {
    req = JSON.parse(trimmed);
  } catch (err) {
    process.stdout.write(JSON.stringify({ id: 0, ok: false, error: "Invalid JSON request" }) + "\n");
    return;
  }

  try {
    const occt = await getOcct();
    const info = convertStepToMeshFile(occt, req.input, req.output);
    process.stdout.write(JSON.stringify({ id: req.id, ok: true, ...info }) + "\n");
  } catch (err) {
    process.stdout.write(
      JSON.stringify({ id: req.id, ok: false, error: String(err && err.message ? err.message : err) }) + "\n"
    );
  }
});

rl.on("close", () => {
  process.exit(0);
});

import { readExact, sourceSize } from "./source.js";

const MAGIC = 0x4c494154;
// Version 2 ends with the PROJJSON of a CRS that has no EPSG code.
const VERSION = 1;
const VERSION_CRS = 2;
const FIXED_SIZE = 22;
const INT64_MIN = -(1n << 63n);
const INT64_MAX = (1n << 63n) - 1n;

// PROJ writes PROJJSON nested 4 to 7 levels deep. The cap matches the core.
const MAX_CRS_DEPTH = 32;
const HEX4 = /^[0-9A-Fa-f]{4}$/;

function notJson(what) {
  return new Error(`Rumi CRS definition is not valid JSON: ${what}`);
}

// JSON.parse accepts deep nesting, \u0000 and unpaired surrogate escapes,
// which the core refuses, so the raw text is scanned for them first.
function scanProjjson(text) {
  let depth = 0;
  let inString = false;
  for (let i = 0; i < text.length; i += 1) {
    const c = text[i];
    if (!inString) {
      if (c === '"') inString = true;
      else if (c === "{" || c === "[") {
        depth += 1;
        if (depth > MAX_CRS_DEPTH) {
          throw new Error(`Rumi CRS definition nests deeper than ${MAX_CRS_DEPTH} levels`);
        }
      } else if (c === "}" || c === "]") depth -= 1;
    } else if (c === '"') {
      inString = false;
    } else if (c === "\\") {
      const hex = text.slice(i + 2, i + 6);
      if (text[i + 1] !== "u" || !HEX4.test(hex)) {
        i += 1;
        continue;
      }
      const unit = Number.parseInt(hex, 16);
      if (unit === 0) throw notJson("a \\u0000 escape");
      if (unit >= 0xdc00 && unit <= 0xdfff) throw notJson("an unpaired surrogate escape");
      if (unit >= 0xd800 && unit <= 0xdbff) {
        const low = text.slice(i + 8, i + 12);
        const next = text.slice(i + 6, i + 8) === "\\u" && HEX4.test(low)
          ? Number.parseInt(low, 16)
          : -1;
        if (next < 0xdc00 || next > 0xdfff) throw notJson("an unpaired surrogate escape");
        i += 6;
      }
      i += 5;
    }
  }
}

function isObject(value) {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function member(value, key) {
  return isObject(value) && Object.hasOwn(value, key) ? value[key] : undefined;
}

// Checks a PROJJSON definition and returns its GeoTIFF model, 1 projected or
// 2 geographic, as the core does.
function crsModel(text) {
  if (text.length === 0) throw new Error("Rumi CRS definition is empty");
  if (text.includes("\0")) throw new Error("Rumi CRS definition contains NUL");
  if (!text.startsWith("{") || !text.endsWith("}")) {
    throw new Error("Rumi CRS definition is not a PROJJSON object");
  }
  scanProjjson(text);
  let value;
  try {
    value = JSON.parse(text);
  } catch {
    throw notJson("JSON.parse refuses it");
  }
  // A BoundCRS adds a transformation to WGS 84; its source CRS is the one
  // the coordinates are in.
  const bound = member(value, "type") === "BoundCRS";
  const crs = bound ? member(value, "source_crs") : value;
  const what = bound ? "the source of the Rumi BoundCRS" : "Rumi CRS definition";
  const type = typeof member(crs, "type") === "string" ? member(crs, "type") : "";
  if (type === "") throw new Error(`${what} has no type`);
  let model;
  if (type === "GeographicCRS" || type === "DerivedGeographicCRS") model = 2;
  else if (type === "ProjectedCRS" || type === "DerivedProjectedCRS") model = 1;
  else if (/^[A-Za-z0-9]{1,40}$/.test(type)) {
    throw new Error(`${what} is of type ${type}; rumi stores a 2-D geographic or projected CRS`);
  } else {
    throw new Error(`${what} has a type rumi does not store`);
  }
  const axes = member(member(crs, "coordinate_system"), "axis");
  if (!Array.isArray(axes)) throw new Error(`${what} has no coordinate_system axis list`);
  if (axes.length !== 2) {
    throw new Error(`${what} has ${axes.length} axes; rumi stores a 2-D geographic or projected CRS`);
  }
  return model;
}

function floorDiv(value, divisor) {
  return value >= 0n
    ? value / divisor
    : -((-value + divisor - 1n) / divisor);
}

function roundedRatio(value, divisor) {
  return floorDiv(2n * value + divisor, 2n * divisor);
}

function bitLength(value) {
  let bits = 0;
  while (value !== 0n) {
    value >>= 1n;
    bits += 1;
  }
  return bits;
}

function packedValue(bytes, index, bits) {
  if (bits === 0) return 0n;
  const at = BigInt(index) * BigInt(bits);
  const first = Number(at >> 3n);
  const shift = Number(at & 7n);
  const count = Math.ceil((shift + bits) / 8);
  let value = 0n;
  for (let byte = 0; byte < count; byte += 1) {
    value |= BigInt(bytes[first + byte]) << BigInt(byte * 8);
  }
  return (value >> BigInt(shift)) & ((1n << BigInt(bits)) - 1n);
}

function residualOf(value) {
  return (value & 1n) === 0n ? value >> 1n : -((value >> 1n) + 1n);
}

function freezeTime(kind, seconds) {
  if (kind === "instant") return Object.freeze(seconds);
  return Object.freeze(Array.from(
    { length: seconds.length / 2 },
    (_, index) => Object.freeze([seconds[index * 2], seconds[index * 2 + 1]]),
  ));
}

export async function readTrailer(
  source,
  offset,
  bands,
  timeCount,
  maxMetadataBytes,
  maxTimeCoordinates,
) {
  const total = await sourceSize(source);
  if (offset > total) throw new RangeError("Rumi trailer starts past the end of the source");
  const length = total - offset;
  if (length > BigInt(maxMetadataBytes)) {
    throw new RangeError("Rumi trailer exceeds maxMetadataBytes");
  }
  const bytes = await readExact(source, offset, Number(length));
  let cursor = 0;
  function take(size) {
    if (!Number.isSafeInteger(size) || size < 0 || cursor > bytes.byteLength - size) {
      throw new RangeError("Rumi trailer exceeds maxMetadataBytes");
    }
    const value = bytes.subarray(cursor, cursor + size);
    cursor += size;
    return value;
  }

  const prefix = take(6);
  const prefixView = new DataView(prefix.buffer, prefix.byteOffset, prefix.byteLength);
  if (prefixView.getUint32(0, true) !== MAGIC) throw new Error("invalid Rumi trailer magic");
  const version = prefixView.getUint16(4, true);
  if (version !== VERSION && version !== VERSION_CRS) {
    throw new Error("unsupported Rumi trailer version");
  }

  const decoder = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });
  const texts = [];
  const unique = new Set();
  for (let band = 0; band < bands; band += 1) {
    const lengthBytes = take(2);
    const length = new DataView(
      lengthBytes.buffer,
      lengthBytes.byteOffset,
      lengthBytes.byteLength,
    ).getUint16(0, true);
    if (length === 0) throw new Error(`band ${band} has an empty description`);
    let text;
    try {
      text = decoder.decode(take(length));
    } catch {
      throw new Error(`band ${band} description is not valid UTF-8`);
    }
    if (text.includes("\0")) throw new Error(`band ${band} description contains NUL`);
    if (unique.has(text)) throw new Error(`band ${band} description is not unique`);
    unique.add(text);
    texts.push(text);
  }

  const fixed = take(FIXED_SIZE);
  const view = new DataView(fixed.buffer, fixed.byteOffset, fixed.byteLength);
  const timeType = view.getUint8(0);
  const timeBits = view.getUint8(1);
  if (timeType !== 1 && timeType !== 2) throw new Error("invalid Rumi time type");
  if (timeBits > 64) throw new Error("Rumi time_bits is greater than 64");
  const timeEpoch = view.getBigInt64(2, true);
  const timeStep = view.getBigInt64(10, true);
  const timeScale = view.getUint32(18, true);
  if (timeScale !== 1 && timeScale !== 86400) throw new Error("invalid Rumi time scale");

  const coordinateCount = timeCount * (timeType === 1 ? 2 : 1);
  if (!Number.isSafeInteger(coordinateCount)
      || coordinateCount > maxTimeCoordinates) {
    throw new RangeError("Rumi time coordinates exceed maxTimeCoordinates");
  }
  const packedLength = Math.ceil(coordinateCount * timeBits / 8);
  const packed = take(packedLength);
  let crs = null;
  let model = null;
  if (version === VERSION_CRS) {
    const lengthBytes = take(2);
    const length = new DataView(
      lengthBytes.buffer,
      lengthBytes.byteOffset,
      lengthBytes.byteLength,
    ).getUint16(0, true);
    if (length === 0) throw new Error("Rumi CRS definition is empty");
    try {
      crs = decoder.decode(take(length));
    } catch {
      throw new Error("Rumi CRS definition is not valid UTF-8");
    }
    model = crsModel(crs);
  }
  if (cursor !== bytes.byteLength) throw new Error("Rumi file has bytes after its trailer");
  const spare = packedLength * 8 - coordinateCount * timeBits;
  if (spare !== 0 && (packed[packedLength - 1] >> (8 - spare)) !== 0) {
    throw new Error("Rumi time residual padding is not zero");
  }
  const coordinates = new Array(coordinateCount);
  let widest = 0;
  for (let index = 0; index < coordinateCount; index += 1) {
    const encoded = packedValue(packed, index, timeBits);
    widest = Math.max(widest, bitLength(encoded));
    const coordinate = timeEpoch + BigInt(index) * timeStep + residualOf(encoded);
    if (coordinate < INT64_MIN || coordinate > INT64_MAX) {
      throw new RangeError(`Rumi time coordinate ${index} overflows int64`);
    }
    coordinates[index] = coordinate;
  }
  if (widest !== timeBits) throw new Error("Rumi time_bits is not canonical");
  if (coordinates[0] !== timeEpoch) throw new Error("Rumi time_epoch is not canonical");
  const expectedStep = coordinateCount < 2
    ? 0n
    : roundedRatio(coordinates.at(-1) - coordinates[0], BigInt(coordinateCount - 1));
  if (timeStep !== expectedStep) throw new Error("Rumi time_step is not canonical");
  if (timeScale === 1 && coordinates.every((value) => value % 86400n === 0n)) {
    throw new Error("Rumi time_scale is not canonical");
  }

  if (timeType === 2) {
    for (let index = 1; index < coordinates.length; index += 1) {
      if (coordinates[index] < coordinates[index - 1]) {
        throw new Error(`Rumi instant ${index} goes backwards`);
      }
    }
  } else {
    for (let index = 0; index < timeCount; index += 1) {
      const start = coordinates[index * 2];
      const end = coordinates[index * 2 + 1];
      if (start >= end) throw new Error(`Rumi interval ${index} is empty or reversed`);
      if (index > 0 && coordinates[index * 2 - 1] > start) {
        throw new Error(`Rumi interval ${index} overlaps the previous interval`);
      }
    }
  }

  const scale = BigInt(timeScale);
  const seconds = coordinates.map((value, index) => {
    const second = value * scale;
    if (second < INT64_MIN || second > INT64_MAX) {
      throw new RangeError(`Rumi time coordinate ${index} in seconds overflows int64`);
    }
    return second;
  });
  const timeKind = timeType === 2 ? "instant" : "interval";
  return Object.freeze({
    bands: Object.freeze(texts),
    time: freezeTime(timeKind, seconds),
    timeKind,
    crs,
    crsModel: model,
    end: offset + BigInt(cursor),
  });
}

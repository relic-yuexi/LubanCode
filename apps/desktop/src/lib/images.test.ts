import { describe, expect, it } from 'vitest';
import {
  buildTurnImagePayload,
  DEFAULT_IMAGE_ONLY_PROMPT,
  MAX_IMAGES_PER_MESSAGE,
  MAX_TOTAL_IMAGE_BASE64_BYTES,
  normalizeImageMediaType,
  resolveTurnTextWithImages,
  stripDataUrlPrefix,
  validateAddingImages,
} from './images';
import type { DraftImageAttachment } from '../types';

function makeImg(id: string, dataLen = 16): DraftImageAttachment {
  const data = 'A'.repeat(dataLen);
  return {
    id,
    mediaType: 'image/png',
    data,
    previewUrl: `data:image/png;base64,${data}`,
    filename: `${id}.png`,
    width: 100,
    height: 80,
    sizeBytes: Math.floor((dataLen * 3) / 4),
  };
}

describe('image helpers', () => {
  it('normalizes MIME types safely', () => {
    expect(normalizeImageMediaType('image/jpg')).toBe('image/jpeg');
    expect(normalizeImageMediaType('IMAGE/WEBP')).toBe('image/webp');
    expect(normalizeImageMediaType('image/gif')).toBe('image/gif');
    expect(normalizeImageMediaType('image/bmp')).toBe('image/png');
    expect(normalizeImageMediaType('')).toBe('image/png');
  });

  it('strips data URL prefixes cleanly', () => {
    expect(stripDataUrlPrefix('data:image/jpg;base64,QUJD\nREU=')).toEqual({
      mediaType: 'image/jpeg',
      data: 'QUJDREU=',
    });
    expect(stripDataUrlPrefix('not-a-data-url')).toBeNull();
  });

  it('builds schema-aligned turn/start image payloads and image-only prompt fallback', () => {
    const img = makeImg('shot-1', 20);
    expect(buildTurnImagePayload(img)).toEqual({
      mediaType: 'image/png',
      data: img.data,
      filename: 'shot-1.png',
      width: 100,
      height: 80,
    });
    expect(resolveTurnTextWithImages('  ', 1)).toBe(DEFAULT_IMAGE_ONLY_PROMPT);
    expect(resolveTurnTextWithImages('看下报错', 1)).toBe('看下报错');
    expect(resolveTurnTextWithImages('', 0)).toBe('');
  });

  it('enforces max count and max total base64 bytes', () => {
    const existing = Array.from({ length: MAX_IMAGES_PER_MESSAGE - 1 }, (_, i) =>
      makeImg(`old-${i}`),
    );
    const countRes = validateAddingImages(existing, [makeImg('new-1'), makeImg('new-2')]);
    expect(countRes.accepted).toHaveLength(1);
    expect(countRes.error).toContain(String(MAX_IMAGES_PER_MESSAGE));

    const oversized = makeImg('huge', MAX_TOTAL_IMAGE_BASE64_BYTES + 4);
    const sizeRes = validateAddingImages([], [oversized, makeImg('tiny', 12)]);
    expect(sizeRes.accepted.map((a) => a.id)).toEqual(['tiny']);
    expect(sizeRes.error).toContain('6 MB');
  });
});

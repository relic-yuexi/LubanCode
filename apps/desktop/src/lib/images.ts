import type { DraftImageAttachment } from '../types';

export const MAX_IMAGES_PER_MESSAGE = 6;
export const MAX_TOTAL_IMAGE_BASE64_BYTES = 6 * 1024 * 1024;
export const MAX_IMAGE_DIMENSION = 2048;
export const COMPRESS_THRESHOLD_BYTES = 2 * 1024 * 1024;
export const DEFAULT_IMAGE_ONLY_PROMPT = '请查看附带的图片。';

const STANDARD_MEDIA_TYPES = new Set([
  'image/png',
  'image/jpeg',
  'image/webp',
  'image/gif',
]);

export function normalizeImageMediaType(raw: string): string {
  const lower = (raw || '').trim().toLowerCase();
  if (lower === 'image/jpg') return 'image/jpeg';
  if (STANDARD_MEDIA_TYPES.has(lower)) return lower;
  return 'image/png';
}

export function stripDataUrlPrefix(
  dataUrl: string,
): { mediaType: string; data: string } | null {
  const trimmed = (dataUrl || '').trim();
  const match = trimmed.match(/^data:([^;,]+)?(?:;base64)?,(.+)$/s);
  if (!match) return null;
  const mediaType = normalizeImageMediaType(match[1] || 'image/png');
  const data = match[2].replace(/\s+/g, '');
  if (!data) return null;
  return { mediaType, data };
}

export function extractClipboardImageFiles(
  clipboardData: DataTransfer | null | undefined,
): File[] {
  if (!clipboardData) return [];
  const files: File[] = [];
  if (clipboardData.items && clipboardData.items.length > 0) {
    for (let i = 0; i < clipboardData.items.length; i += 1) {
      const item = clipboardData.items[i];
      if (item.kind === 'file' && item.type.startsWith('image/')) {
        const f = item.getAsFile();
        if (f) files.push(f);
      }
    }
  }
  if (files.length === 0 && clipboardData.files && clipboardData.files.length > 0) {
    for (let i = 0; i < clipboardData.files.length; i += 1) {
      const f = clipboardData.files[i];
      if (f.type.startsWith('image/')) files.push(f);
    }
  }
  return files;
}

export function buildTurnImagePayload(att: DraftImageAttachment): {
  mediaType: string;
  data: string;
  filename?: string;
  width?: number;
  height?: number;
} {
  return {
    mediaType: normalizeImageMediaType(att.mediaType),
    data: att.data,
    ...(att.filename ? { filename: att.filename } : {}),
    ...(typeof att.width === 'number' && att.width > 0 ? { width: Math.round(att.width) } : {}),
    ...(typeof att.height === 'number' && att.height > 0 ? { height: Math.round(att.height) } : {}),
  };
}

export function resolveTurnTextWithImages(text: string, imageCount: number): string {
  const trimmed = text.trim();
  if (trimmed.length > 0) return trimmed;
  return imageCount > 0 ? DEFAULT_IMAGE_ONLY_PROMPT : '';
}

export function validateAddingImages(
  existing: DraftImageAttachment[],
  incoming: DraftImageAttachment[],
): { accepted: DraftImageAttachment[]; error?: string } {
  const accepted: DraftImageAttachment[] = [];
  let totalBytes = existing.reduce((sum, img) => sum + img.data.length, 0);
  let count = existing.length;
  let error: string | undefined;

  for (const img of incoming) {
    if (count >= MAX_IMAGES_PER_MESSAGE) {
      error = `单条消息最多附加 ${MAX_IMAGES_PER_MESSAGE} 张图片`;
      break;
    }
    if (totalBytes + img.data.length > MAX_TOTAL_IMAGE_BASE64_BYTES) {
      error = '图片总大小超过 6 MB 上限（请减少图片数量或压缩后重试）';
      continue;
    }
    accepted.push(img);
    totalBytes += img.data.length;
    count += 1;
  }

  return { accepted, error };
}

function makeAttachmentId(): string {
  const rand =
    typeof crypto !== 'undefined' && typeof crypto.randomUUID === 'function'
      ? crypto.randomUUID().slice(0, 8)
      : Math.random().toString(36).slice(2, 10);
  return `img-${Date.now().toString(36)}-${rand}`;
}

function readFileAsDataUrl(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => {
      if (typeof reader.result === 'string') {
        resolve(reader.result);
      } else {
        reject(new Error('读取图片数据失败'));
      }
    };
    reader.onerror = () => reject(reader.error || new Error('读取图片文件失败'));
    reader.readAsDataURL(file);
  });
}

function loadImageElement(src: string): Promise<HTMLImageElement> {
  return new Promise((resolve, reject) => {
    const img = new Image();
    img.onload = () => resolve(img);
    img.onerror = () => reject(new Error('解析图片尺寸失败'));
    img.src = src;
  });
}

export async function processImageFile(file: File): Promise<DraftImageAttachment> {
  const rawDataUrl = await readFileAsDataUrl(file);
  const rawParsed = stripDataUrlPrefix(rawDataUrl);
  if (!rawParsed) {
    throw new Error(`无法解析图片: ${file.name || '剪贴板图片'}`);
  }

  const rawMime = (file.type || rawParsed.mediaType || '').toLowerCase();
  const isStandardMime = STANDARD_MEDIA_TYPES.has(
    rawMime === 'image/jpg' ? 'image/jpeg' : rawMime,
  );
  const isGif = rawMime === 'image/gif';

  let finalMediaType = normalizeImageMediaType(rawMime || rawParsed.mediaType);
  let finalData = rawParsed.data;
  let width: number | undefined;
  let height: number | undefined;

  try {
    const img = await loadImageElement(rawDataUrl);
    width = img.naturalWidth || img.width || undefined;
    height = img.naturalHeight || img.height || undefined;

    const exceedsDim =
      Boolean(width && width > MAX_IMAGE_DIMENSION) ||
      Boolean(height && height > MAX_IMAGE_DIMENSION);
    const exceedsBytes = file.size > COMPRESS_THRESHOLD_BYTES || finalData.length > COMPRESS_THRESHOLD_BYTES;

    if (!isGif && (exceedsDim || exceedsBytes || !isStandardMime) && width && height) {
      const scale = Math.min(1, MAX_IMAGE_DIMENSION / Math.max(width, height));
      const targetW = Math.max(1, Math.round(width * scale));
      const targetH = Math.max(1, Math.round(height * scale));
      const canvas = document.createElement('canvas');
      canvas.width = targetW;
      canvas.height = targetH;
      const ctx = canvas.getContext('2d');
      if (ctx) {
        ctx.drawImage(img, 0, 0, targetW, targetH);
        const compressedUrl = canvas.toDataURL('image/jpeg', 0.86);
        const compressedParsed = stripDataUrlPrefix(compressedUrl);
        if (compressedParsed) {
          finalMediaType = compressedParsed.mediaType;
          finalData = compressedParsed.data;
          width = targetW;
          height = targetH;
        }
      }
    }
  } catch {
    // Keep original base64 payload if Image/Canvas decode is unavailable.
  }

  const previewUrl = `data:${finalMediaType};base64,${finalData}`;
  return {
    id: makeAttachmentId(),
    mediaType: finalMediaType,
    data: finalData,
    previewUrl,
    filename: file.name || undefined,
    width,
    height,
    sizeBytes: Math.floor((finalData.length * 3) / 4),
  };
}

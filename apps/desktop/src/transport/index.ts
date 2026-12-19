import { BrowserWsTransport } from './browserWsTransport';
import { TauriIpcTransport, isTauriRuntime } from './tauriTransport';
import type { StudioTransport } from './types';

export type { StudioTransport, TransportEventListener, RemoteConnectOptions } from './types';
export { isTauriRuntime, TauriIpcTransport, BrowserWsTransport };

export function createStudioTransport(): StudioTransport {
  if (isTauriRuntime()) {
    return new TauriIpcTransport();
  }
  return new BrowserWsTransport();
}

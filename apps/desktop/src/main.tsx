import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import { App } from './App';
import { CompanionPetView } from './components/CompanionPetView';
import './styles/studio.css';

const rootEl = document.getElementById('root');
if (!rootEl) {
  throw new Error('Missing #root element');
}

const isPetMode =
  typeof window !== 'undefined' &&
  new URLSearchParams(window.location.search).get('mode') === 'pet';

if (isPetMode) {
  document.documentElement.dataset.mode = 'pet';
}

createRoot(rootEl).render(
  <StrictMode>{isPetMode ? <CompanionPetView /> : <App />}</StrictMode>,
);

import { defineConfig } from 'cf/config';

export default defineConfig({
  worker: {
    name: 'stillmic-website',
    compatibilityDate: '2026-11-05',
    workersDev: true,
    previewUrls: false,
    assets: {
      notFoundHandling: '404-page',
    },
    domains: ['stillmic.robin.build'],
  },
});

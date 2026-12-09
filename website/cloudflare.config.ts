import { defineConfig } from 'cf/config';

export default defineConfig({
  accountId: '81b27ab7c6fe3a3b3a0e6d31f7d2a381',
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

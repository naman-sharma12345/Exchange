import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";

// In development the UI runs on Vite (:5173) and talks to a running kx-gateway.
// KX_GATEWAY=http://127.0.0.1:8081 npm run dev   -> point at the replay instance.
const gateway = process.env.KX_GATEWAY ?? "http://127.0.0.1:8080";

export default defineConfig({
  plugins: [react()],
  // Inline (empty) PostCSS config: never pick up a postcss.config.* from a parent folder.
  css: { postcss: { plugins: [] } },
  server: {
    proxy: {
      "/api": gateway,
      "/ws": { target: gateway.replace(/^http/, "ws"), ws: true },
    },
  },
  build: {
    outDir: "dist",
    sourcemap: false,
    chunkSizeWarningLimit: 700,
  },
});

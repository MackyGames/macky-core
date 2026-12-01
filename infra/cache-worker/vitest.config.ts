import { cloudflareTest } from "@cloudflare/vitest-plugin";
import { defineConfig } from "vitest/config";

// Corre las pruebas dentro de workerd (miniflare) con un R2 y los bindings de limite locales:
// nada toca la cuenta de Cloudflare.
export default defineConfig({
  plugins: [cloudflareTest({ wrangler: { configPath: "./wrangler.toml" } })],
  test: { include: ["test/**/*.test.ts"] },
});

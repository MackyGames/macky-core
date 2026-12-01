declare namespace Cloudflare {
  interface Env {
    BUCKET: R2Bucket;
    RL_IP: RateLimit;
    RL_INSTALL: RateLimit;
  }
}

"""
Pre-build patch: Inject long-lived Cache-Control headers into
GwWebServer::sendEmbeddedFile, AND add a heap-admission gate at the top
of GwWebServer::handleAsyncWebRequest so dynamic API endpoints return
503 when the device is already low on heap.

Both edits avoid modifying the core gwwebserver source by patching
in-place during the PlatformIO pre stage. Idempotent: re-running on an
already-patched file is a no-op.
"""

Import("env")  # noqa: F821
import os
import re


CACHE_HEADER_LINE = '    response->addHeader(F("Cache-Control"), F("public,max-age=31536000,immutable"));'
CACHE_SENTINEL = "halmet: cache-control patch"

HEAP_SENTINEL = "halmet: heap admission patch"
HEAP_GATE_BLOCK = '''  // halmet: heap admission patch
  // Refuse dynamic API requests when free heap is below the threshold so we
  // don't allocate request/response/queue buffers we cannot afford.
  #ifndef HALMET_HTTP_MIN_HEAP
  #define HALMET_HTTP_MIN_HEAP 20000
  #endif
  if (ESP.getFreeHeap() < HALMET_HTTP_MIN_HEAP) {
    if (msg) msg->unref();
    request->send(503, "text/plain", "low memory");
    return;
  }
'''


def _inject_cache_header(content):
    if CACHE_SENTINEL in content:
        return content, False, "cache header already present"
    pattern = re.compile(
        r'(response->addHeader\(F\("Content-Encoding"\), F\("gzip"\)\);)'
    )
    if not pattern.search(content):
        return content, False, "cache anchor not found"
    new_content = pattern.sub(
        r'\1\n' + CACHE_HEADER_LINE + '  // ' + CACHE_SENTINEL + '\n',
        content, count=1,
    )
    return new_content, True, "cache header injected"


def _inject_heap_gate(content):
    if HEAP_SENTINEL in content:
        return content, False, "heap gate already present"
    # Anchor: the opening brace of handleAsyncWebRequest's body.
    pattern = re.compile(
        r'(void\s+GwWebServer::handleAsyncWebRequest\s*\([^)]*\)\s*\{\s*\n)'
    )
    if not pattern.search(content):
        return content, False, "handleAsyncWebRequest anchor not found"
    new_content = pattern.sub(r'\1' + HEAP_GATE_BLOCK, content, count=1)
    return new_content, True, "heap gate injected"


def patch_gwwebserver(project_dir):
    target = os.path.join(project_dir, "lib", "gwwebserver", "GwWebServer.cpp")
    if not os.path.exists(target):
        print("[patch_webserver_cache] GwWebServer.cpp not found, skipping")
        return

    with open(target, "r") as f:
        content = f.read()
    original = content

    content, changed_cache, cache_msg = _inject_cache_header(content)
    print(f"[patch_webserver_cache] {cache_msg}")

    content, changed_heap, heap_msg = _inject_heap_gate(content)
    print(f"[patch_webserver_cache] {heap_msg}")

    if content != original:
        with open(target, "w") as f:
            f.write(content)


project_dir = env.subst("$PROJECT_DIR")  # noqa: F821
patch_gwwebserver(project_dir)

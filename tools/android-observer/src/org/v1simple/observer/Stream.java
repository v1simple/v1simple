package org.v1simple.observer;

import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.Instrumentation;
import android.app.UiAutomation;
import android.graphics.Rect;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Base64;
import android.util.Xml;
import android.view.accessibility.AccessibilityNodeInfo;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.List;
import java.util.HashSet;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import org.json.JSONObject;
import org.json.JSONArray;
import org.xmlpull.v1.XmlSerializer;

/** Bounded passive observations. No input, waitForIdle, or stability filtering. */
public final class Stream extends Instrumentation {
    private static final int MAX_NODES = 5000;
    private static final int MAX_XML_BYTES = 196608;
    private static final int MAX_TOTAL_XML_BYTES = 16777216;
    private static final int MAX_SAMPLES = 2000;
    private static final int CHILD_PREFETCHING_FLAGS = AccessibilityNodeInfo.FLAG_PREFETCH_DESCENDANTS_HYBRID;
    private final Object lock = new Object();
    private String request = "";
    private String apkHash = "";
    private int durationMs;
    private int intervalMs;
    private String[] resourceIds = new String[0];
    private volatile boolean completed;
    private volatile long activeStartNs;
    private volatile int activeSequence;
    private long startedNs;
    private long deadlineNs;
    private int samples;
    private int completeCount;
    private int errorCount;
    private int totalBytes;
    private volatile int nodeCount;
    private long sampleDeadlineNs;
    private long previousEndNs;
    private long maxGapNs;

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        try {
            request = args == null ? "" : args.getString("request", "");
            durationMs = Integer.parseInt(args == null ? "0" : args.getString("duration_ms", "0"));
            intervalMs = Integer.parseInt(args == null ? "0" : args.getString("interval_ms", "0"));
            if (!request.matches("[a-f0-9]{32}") || durationMs < 100 || durationMs > 60000
                    || intervalMs < 20 || intervalMs > 1000) {
                throw new IllegalArgumentException();
            }
            String encoded = args == null ? "" : args.getString("resource_ids_base64", "");
            if (!encoded.isEmpty()) {
                if (encoded.length() > 8192) {
                    throw new IllegalArgumentException();
                }
                JSONArray ids = new JSONArray(new String(Base64.decode(encoded, Base64.NO_WRAP), StandardCharsets.UTF_8));
                if (ids.length() < 1 || ids.length() > 20) {
                    throw new IllegalArgumentException();
                }
                resourceIds = new String[ids.length()];
                HashSet<String> distinct = new HashSet<>();
                for (int index = 0; index < ids.length(); index++) {
                    if (!(ids.get(index) instanceof String)) {
                        throw new IllegalArgumentException();
                    }
                    String id = ids.getString(index);
                    if (id.length() > 256 || !id.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)*:id/[A-Za-z_][A-Za-z0-9_]*")
                            || !distinct.add(id)) {
                        throw new IllegalArgumentException();
                    }
                    resourceIds[index] = id;
                }
            }
        } catch (Exception failure) {
            finishStream(false, "invalid_arguments");
            return;
        }
        start();
    }

    @Override public void onStart() {
        ScheduledExecutorService watchdog = Executors.newSingleThreadScheduledExecutor();
        watchdog.schedule(() -> finishStream(false, "watchdog_deadline"), durationMs+5000, TimeUnit.MILLISECONDS);
        try {
            apkHash = ownApkHash();
            if (Build.VERSION.SDK_INT < 34) {
                finishStream(false, "cache_api_unavailable");
                return;
            }
            UiAutomation automation = getUiAutomation(UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            if (automation == null) {
                finishStream(false, "automation_unavailable");
                return;
            }
            AccessibilityServiceInfo info = automation.getServiceInfo();
            info.flags |= AccessibilityServiceInfo.FLAG_REPORT_VIEW_IDS
                    | AccessibilityServiceInfo.FLAG_INCLUDE_NOT_IMPORTANT_VIEWS;
            automation.setServiceInfo(info);
            startedNs = SystemClock.elapsedRealtimeNanos();
            deadlineNs = startedNs+TimeUnit.MILLISECONDS.toNanos(durationMs);
            JSONObject header = common("header");
            header.put("device_start_ns", startedNs);
            header.put("duration_ms", durationMs);
            header.put("interval_ms", intervalMs);
            header.put("max_nodes", MAX_NODES);
            header.put("max_xml_bytes", MAX_XML_BYTES);
            header.put("max_total_xml_bytes", MAX_TOTAL_XML_BYTES);
            header.put("max_samples", MAX_SAMPLES);
            header.put("sample_timeout_ms", 500);
            header.put("clock", "elapsedRealtimeNanos");
            header.put("cache_mode", "clearCache_before_each_attempt");
            header.put("child_prefetching_strategy", resourceIds.length == 0 ? "hybrid" : "not_applicable");
            header.put("child_prefetching_flags", resourceIds.length == 0 ? CHILD_PREFETCHING_FLAGS : 0);
            header.put("observation_scope", resourceIds.length == 0 ? "full_hierarchy" : "resource_ids");
            header.put("resource_ids", new JSONArray(resourceIds));
            header.put("query_completion_semantics", resourceIds.length == 0 ? "not_applicable" : "public_api_returned_list");
            header.put("window_identity_source", "UiAutomation.active_window_root");
            header.put("helper_pid", android.os.Process.myPid());
            synchronized (lock) {
                if (!completed) {
                    send(header);
                }
            }
            while (!completed && SystemClock.elapsedRealtimeNanos() < deadlineNs) {
                if (samples >= MAX_SAMPLES) {
                    finishStream(false, "sample_limit");
                    return;
                }
                long start = SystemClock.elapsedRealtimeNanos();
                nodeCount = 0;
                activeStartNs = start;
                activeSequence = samples+1;
                sampleDeadlineNs = Math.min(deadlineNs, start+TimeUnit.MILLISECONDS.toNanos(500));
                JSONObject sample = common("sample");
                sample.put("seq", activeSequence);
                sample.put("device_start_ns", start);
                sample.put("root_package", "");
                sample.put("window_id", -1);
                JSONArray queries = new JSONArray();
                sample.put("resource_queries", queries);
                byte[] bytes = null;
                boolean byteLimit = false;
                try {
                    checkDeadline();
                    if (!automation.clearCache()) {
                        throw new ReadFailure("cache_clear_failed");
                    }
                    AccessibilityNodeInfo root = automation.getRootInActiveWindow();
                    if (root == null) {
                        throw new ReadFailure("root_unavailable");
                    }
                    try {
                        sample.put("root_package", string(root.getPackageName()));
                        sample.put("window_id", root.getWindowId());
                        sample.put("root_observed_ns", SystemClock.elapsedRealtimeNanos());
                        LimitedWriter writer = new LimitedWriter();
                        XmlSerializer xml = Xml.newSerializer();
                        xml.setOutput(writer);
                        xml.startDocument("UTF-8", true);
                        xml.startTag(null, "hierarchy");
                        xml.attribute(null, "backend", "stream");
                        xml.attribute(null, "scope", resourceIds.length == 0 ? "full_hierarchy" : "resource_ids");
                        if (resourceIds.length == 0) {
                            append(xml, root, 0);
                        } else {
                            appendFlat(xml, root, "active_root", null);
                            int rootWindow = root.getWindowId();
                            String rootPackage = string(root.getPackageName());
                            for (String id : resourceIds) {
                                checkDeadline();
                                List<AccessibilityNodeInfo> matches = root.findAccessibilityNodeInfosByViewId(id);
                                if (matches == null) {
                                    throw new ReadFailure("resource_query_failed");
                                }
                                try {
                                    checkDeadline();
                                    JSONObject query = new JSONObject();
                                    query.put("resource_id", id);
                                    query.put("match_count", matches.size());
                                    queries.put(query);
                                    for (AccessibilityNodeInfo match : matches) {
                                        if (match == null || match.getWindowId() != rootWindow
                                                || !rootPackage.equals(string(match.getPackageName()))
                                                || !id.equals(string(match.getViewIdResourceName()))) {
                                            throw new ReadFailure("resource_query_failed");
                                        }
                                        appendFlat(xml, match, "resource_match", id);
                                    }
                                } finally {
                                    for (AccessibilityNodeInfo match : matches) {
                                        if (match != null) {
                                            recycle(match);
                                        }
                                    }
                                }
                            }
                            checkDeadline();
                            if (!root.refresh() || root.getWindowId() != rootWindow
                                    || !rootPackage.equals(string(root.getPackageName()))) {
                                throw new ReadFailure("window_changed");
                            }
                        }
                        xml.endTag(null, "hierarchy");
                        xml.endDocument();
                        bytes = writer.toString().getBytes(StandardCharsets.UTF_8);
                    } finally {
                        recycle(root);
                    }
                    checkDeadline();
                    if (bytes.length > MAX_XML_BYTES) {
                        throw new ReadFailure("hierarchy_too_large");
                    }
                    if (totalBytes+bytes.length > MAX_TOTAL_XML_BYTES) {
                        byteLimit = true;
                        throw new ReadFailure("hierarchy_too_large");
                    }
                    sample.put("state", "complete");
                    sample.put("node_count", nodeCount);
                    sample.put("xml_base64", Base64.encodeToString(bytes, Base64.NO_WRAP));
                } catch (ReadFailure failure) {
                    sample.put("state", "error");
                    sample.put("error", failure.code);
                } catch (Exception failure) {
                    sample.put("state", "error");
                    sample.put("error", "observation_failed");
                }
                sample.put("nodes_visited", nodeCount);
                sample.put("device_end_ns", SystemClock.elapsedRealtimeNanos());
                emitSample(sample, bytes);
                if (byteLimit) {
                    finishStream(false, "xml_byte_limit");
                    return;
                }
                // Missed periods are gaps, never invented samples or backfilled reads.
                long delayNs = start+TimeUnit.MILLISECONDS.toNanos(intervalMs)-SystemClock.elapsedRealtimeNanos();
                if (delayNs > 0) {
                    SystemClock.sleep(Math.min((delayNs+999999)/1000000, intervalMs));
                }
            }
            finishStream(true, "duration_elapsed");
        } catch (Exception failure) {
            finishStream(false, "stream_failed");
        } finally {
            watchdog.shutdownNow();
        }
    }

    private JSONObject common(String kind) throws Exception {
        JSONObject value = new JSONObject();
        value.put("kind", kind);
        value.put("request", request);
        value.put("stream_protocol", 1);
        value.put("helper_version", "1.14");
        value.put("helper_apk_sha256", apkHash);
        return value;
    }

    private void send(JSONObject event) {
        Bundle bundle = new Bundle();
        bundle.putString("stream_event", Base64.encodeToString(event.toString().getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP));
        sendStatus(0, bundle);
    }

    private void emitSample(JSONObject sample, byte[] bytes) throws Exception {
        synchronized (lock) {
            if (completed) {
                return;
            }
            long start = sample.getLong("device_start_ns");
            if (previousEndNs > 0) {
                maxGapNs = Math.max(maxGapNs, start-previousEndNs);
            }
            previousEndNs = sample.getLong("device_end_ns");
            samples++;
            if (sample.getString("state").equals("complete")) {
                completeCount++;
                totalBytes += bytes.length;
            } else {
                errorCount++;
            }
            send(sample);
        }
    }

    private void finishStream(boolean success, String reason) {
        synchronized (lock) {
            if (completed) {
                return;
            }
            try {
                if (activeSequence > samples) {
                    JSONObject sample = common("sample");
                    sample.put("seq", activeSequence);
                    sample.put("state", "error");
                    sample.put("error", "sample_deadline");
                    sample.put("device_start_ns", activeStartNs);
                    sample.put("device_end_ns", SystemClock.elapsedRealtimeNanos());
                    sample.put("root_package", "");
                    sample.put("window_id", -1);
                    sample.put("nodes_visited", nodeCount);
                    sample.put("resource_queries", new JSONArray());
                    emitSample(sample, null);
                }
                completed = true;
                JSONObject result = common("final");
                result.put("completed", success);
                result.put("reason", reason);
                result.put("device_start_ns", startedNs);
                result.put("device_end_ns", SystemClock.elapsedRealtimeNanos());
                result.put("sample_count", samples);
                result.put("complete_count", completeCount);
                result.put("error_count", errorCount);
                result.put("total_xml_bytes", totalBytes);
                result.put("max_device_gap_ns", maxGapNs);
                result.put("cleanup", "Instrumentation.finish");
                Bundle bundle = new Bundle();
                bundle.putString("stream_event", Base64.encodeToString(result.toString().getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP));
                // Instrumentation.finish owns release of its UiAutomation connection.
                finish(success ? -1 : 0, bundle);
            } catch (Exception failure) {
                completed = true;
                finish(0, new Bundle());
            }
        }
    }

    private void checkDeadline() throws ReadFailure {
        if (completed || SystemClock.elapsedRealtimeNanos() >= sampleDeadlineNs) {
            throw new ReadFailure("sample_deadline");
        }
    }

    private void append(XmlSerializer xml, AccessibilityNodeInfo node, int depth) throws Exception {
        checkDeadline();
        if (++nodeCount > MAX_NODES || depth > 128) {
            throw new ReadFailure("hierarchy_limit_exceeded");
        }
        xml.startTag(null, "node");
        attributes(xml, node);
        int children = node.getChildCount();
        for (int index = 0; index < children; index++) {
            checkDeadline();
            AccessibilityNodeInfo child = node.getChild(index, CHILD_PREFETCHING_FLAGS);
            if (child == null) {
                throw new ReadFailure("hierarchy_changed");
            }
            try {
                append(xml, child, depth+1);
            } finally {
                recycle(child);
            }
        }
        if (node.getChildCount() != children) {
            throw new ReadFailure("hierarchy_changed");
        }
        xml.endTag(null, "node");
    }

    private void appendFlat(XmlSerializer xml, AccessibilityNodeInfo node, String role, String query) throws Exception {
        checkDeadline();
        if (++nodeCount > MAX_NODES) {
            throw new ReadFailure("hierarchy_limit_exceeded");
        }
        xml.startTag(null, "node");
        attribute(xml, "observation-role", role);
        if (query != null) {
            attribute(xml, "query-resource-id", query);
        }
        attributes(xml, node);
        xml.endTag(null, "node");
    }

    private void attributes(XmlSerializer xml, AccessibilityNodeInfo node) throws Exception {
        attribute(xml, "text", node.isPassword() ? "" : node.getText());
        attribute(xml, "resource-id", node.getViewIdResourceName());
        attribute(xml, "class", node.getClassName());
        attribute(xml, "package", node.getPackageName());
        attribute(xml, "content-desc", node.isPassword() ? "" : node.getContentDescription());
        attribute(xml, "enabled", Boolean.toString(node.isEnabled()));
        attribute(xml, "clickable", Boolean.toString(node.isClickable()));
        attribute(xml, "long-clickable", Boolean.toString(node.isLongClickable()));
        attribute(xml, "checked", Boolean.toString(node.isChecked()));
        attribute(xml, "selected", Boolean.toString(node.isSelected()));
        attribute(xml, "visible-to-user", Boolean.toString(node.isVisibleToUser()));
        attribute(xml, "window-id", Integer.toString(node.getWindowId()));
        Rect bounds = new Rect();
        node.getBoundsInScreen(bounds);
        attribute(xml, "bounds", "["+bounds.left+","+bounds.top+"]["+bounds.right+","+bounds.bottom+"]");
    }

    private static void attribute(XmlSerializer xml, String name, CharSequence value) throws Exception {
        String text = string(value);
        if (text.length() > 8192) {
            throw new ReadFailure("hierarchy_text_limit_exceeded");
        }
        xml.attribute(null, name, text);
    }

    private String ownApkHash() throws Exception {
        File file = new File(getContext().getApplicationInfo().sourceDir);
        if (!getContext().getPackageName().equals("org.v1simple.observer") || file.length() > 16777216) {
            throw new IOException("owned helper APK is unavailable");
        }
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (FileInputStream input = new FileInputStream(file)) {
            byte[] buffer = new byte[8192];
            int length;
            while ((length = input.read(buffer)) != -1) {
                digest.update(buffer, 0, length);
            }
        }
        StringBuilder value = new StringBuilder();
        for (byte b : digest.digest()) {
            value.append(String.format(java.util.Locale.ROOT, "%02x", b & 255));
        }
        return value.toString();
    }

    private static String string(CharSequence value) { return value == null ? "" : value.toString(); }
    @SuppressWarnings("deprecation")
    private static void recycle(AccessibilityNodeInfo node) { node.recycle(); }
    private static final class ReadFailure extends Exception {
        private static final long serialVersionUID = 1L;
        final String code;
        ReadFailure(String code) { this.code = code; }
    }
    private static final class LimitedWriter extends Writer {
        private final StringBuilder value = new StringBuilder();
        @Override public void write(char[] chars, int offset, int length) throws IOException {
            if (value.length()+length > MAX_XML_BYTES) {
                throw new IOException("hierarchy size limit");
            }
            value.append(chars, offset, length);
        }
        @Override public void flush() { }
        @Override public void close() { }
        @Override public String toString() { return value.toString(); }
    }
}

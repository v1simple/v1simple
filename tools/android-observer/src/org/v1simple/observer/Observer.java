package org.v1simple.observer;

import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.Instrumentation;
import android.app.UiAutomation;
import android.graphics.Rect;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Base64;
import android.util.Xml;
import android.view.accessibility.AccessibilityNodeInfo;
import java.io.IOException;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import org.xmlpull.v1.XmlSerializer;

/** One bounded accessibility observation. Never waits for idle or sends input. */
public final class Observer extends Instrumentation {
    private static final int MAX_NODES = 5000;
    private static final int MAX_DEPTH = 128;
    private static final int MAX_XML_BYTES = 196608;
    private final AtomicBoolean completed = new AtomicBoolean();
    private final AtomicBoolean awaitingRoot = new AtomicBoolean();
    private String request;
    private int timeoutMs;
    private int nodeCount;
    private long startedNs;
    private long deadlineNs;

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        request = args == null ? "" : args.getString("request", "");
        try {
            timeoutMs = Integer.parseInt(args == null ? "5000" : args.getString("timeout_ms", "5000"));
            if (!request.matches("[a-f0-9]{32}") || timeoutMs < 100 || timeoutMs > 10000) {
                throw new IllegalArgumentException();
            }
        } catch (RuntimeException failure) {
            report("invalid_arguments", null);
            return;
        }
        start();
    }

    @Override public void onStart() {
        startedNs = SystemClock.elapsedRealtimeNanos();
        deadlineNs = startedNs + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        ScheduledExecutorService watchdog = Executors.newSingleThreadScheduledExecutor();
        watchdog.schedule(() -> report(awaitingRoot.get() ? "root_unavailable" : "deadline_exceeded", null),
                timeoutMs, TimeUnit.MILLISECONDS);
        try {
            UiAutomation automation = getUiAutomation(UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            if (automation == null) {
                report("automation_unavailable", null);
                return;
            }
            AccessibilityServiceInfo info = automation.getServiceInfo();
            info.flags |= AccessibilityServiceInfo.FLAG_REPORT_VIEW_IDS
                    | AccessibilityServiceInfo.FLAG_INCLUDE_NOT_IMPORTANT_VIEWS;
            automation.setServiceInfo(info);
            // Accessibility connection startup can precede root availability.
            // Poll only for a non-null root, never for idle or stable content.
            awaitingRoot.set(true);
            AccessibilityNodeInfo root;
            while (true) {
                if (completed.get() || SystemClock.elapsedRealtimeNanos() >= deadlineNs) {
                    throw new ObservationFailure("root_unavailable");
                }
                root = automation.getRootInActiveWindow();
                if (root != null) {
                    break;
                }
                SystemClock.sleep(16);
            }
            awaitingRoot.set(false);
            LimitedWriter writer = new LimitedWriter();
            XmlSerializer xml = Xml.newSerializer();
            xml.setOutput(writer);
            xml.startDocument("UTF-8", true);
            xml.startTag(null, "hierarchy");
            xml.attribute(null, "backend", "observer");
            try {
                append(xml, root, 0, 0);
            } finally {
                recycle(root);
            }
            xml.endTag(null, "hierarchy");
            xml.endDocument();
            byte[] bytes = writer.toString().getBytes(StandardCharsets.UTF_8);
            if (bytes.length > MAX_XML_BYTES) {
                report("hierarchy_too_large", null);
                return;
            }
            checkDeadline();
            report(null, bytes);
        } catch (ObservationFailure failure) {
            report(failure.code, null);
        } catch (Exception failure) {
            // Exception messages can include private UI content; return only its category.
            report("observation_failed", null);
        } finally {
            watchdog.shutdownNow();
        }
    }

    private void checkDeadline() throws ObservationFailure {
        if (completed.get() || SystemClock.elapsedRealtimeNanos() > deadlineNs) {
            throw new ObservationFailure("deadline_exceeded");
        }
    }

    private void append(XmlSerializer xml, AccessibilityNodeInfo node, int index, int depth)
            throws IOException, ObservationFailure {
        checkDeadline();
        if (++nodeCount > MAX_NODES || depth > MAX_DEPTH) {
            throw new ObservationFailure("hierarchy_limit_exceeded");
        }
        xml.startTag(null, "node");
        attribute(xml, "index", Integer.toString(index));
        attribute(xml, "text", node.isPassword() ? "" : node.getText());
        attribute(xml, "resource-id", node.getViewIdResourceName());
        attribute(xml, "class", node.getClassName());
        attribute(xml, "package", node.getPackageName());
        attribute(xml, "content-desc", node.isPassword() ? "" : node.getContentDescription());
        attribute(xml, "checkable", Boolean.toString(node.isCheckable()));
        attribute(xml, "checked", Boolean.toString(node.isChecked()));
        attribute(xml, "clickable", Boolean.toString(node.isClickable()));
        attribute(xml, "enabled", Boolean.toString(node.isEnabled()));
        attribute(xml, "focusable", Boolean.toString(node.isFocusable()));
        attribute(xml, "focused", Boolean.toString(node.isFocused()));
        attribute(xml, "scrollable", Boolean.toString(node.isScrollable()));
        attribute(xml, "long-clickable", Boolean.toString(node.isLongClickable()));
        attribute(xml, "password", Boolean.toString(node.isPassword()));
        attribute(xml, "selected", Boolean.toString(node.isSelected()));
        attribute(xml, "visible-to-user", Boolean.toString(node.isVisibleToUser()));
        java.util.TreeSet<Integer> actions = new java.util.TreeSet<>();
        for (AccessibilityNodeInfo.AccessibilityAction action : node.getActionList()) {
            actions.add(action.getId());
        }
        StringBuilder actionIds = new StringBuilder();
        for (int id : actions) {
            if (actionIds.length() > 0) { actionIds.append(','); }
            actionIds.append(id);
        }
        attribute(xml, "actions", actionIds.toString());
        AccessibilityNodeInfo.RangeInfo range = node.getRangeInfo();
        if (range != null) {
            if (!Float.isFinite(range.getMin()) || !Float.isFinite(range.getMax())
                    || !Float.isFinite(range.getCurrent()) || range.getMin() > range.getCurrent()
                    || range.getCurrent() > range.getMax()) {
                throw new ObservationFailure("invalid_range_metadata");
            }
            attribute(xml, "range-type", Integer.toString(range.getType()));
            attribute(xml, "range-min", Float.toString(range.getMin()));
            attribute(xml, "range-max", Float.toString(range.getMax()));
            attribute(xml, "range-current", Float.toString(range.getCurrent()));
        }
        Rect bounds = new Rect();
        node.getBoundsInScreen(bounds);
        attribute(xml, "bounds", "[" + bounds.left + "," + bounds.top + "]["
                + bounds.right + "," + bounds.bottom + "]");
        int children = node.getChildCount();
        for (int childIndex = 0; childIndex < children; childIndex++) {
            checkDeadline();
            AccessibilityNodeInfo child = node.getChild(childIndex);
            if (child == null) {
                throw new ObservationFailure("hierarchy_changed");
            }
            try {
                append(xml, child, childIndex, depth + 1);
            } finally {
                recycle(child);
            }
        }
        if (node.getChildCount() != children) {
            throw new ObservationFailure("hierarchy_changed");
        }
        xml.endTag(null, "node");
    }

    private static void attribute(XmlSerializer xml, String name, CharSequence value)
            throws IOException, ObservationFailure {
        String text = value == null ? "" : value.toString();
        if (text.length() > 8192) {
            throw new ObservationFailure("hierarchy_text_limit_exceeded");
        }
        xml.attribute(null, name, text);
    }

    @SuppressWarnings("deprecation")
    private static void recycle(AccessibilityNodeInfo node) {
        node.recycle();
    }

    private void report(String error, byte[] xml) {
        if (!completed.compareAndSet(false, true)) {
            return;
        }
        Bundle result = new Bundle();
        result.putString("request", request);
        result.putString("observer_protocol", "1");
        result.putString("observer_version", "1.11");
        result.putString("device_start_ns", Long.toString(startedNs));
        result.putString("device_end_ns", Long.toString(SystemClock.elapsedRealtimeNanos()));
        result.putString("node_count", Integer.toString(nodeCount));
        if (error != null) {
            result.putString("observer_error", error);
        } else {
            result.putString("xml_base64", Base64.encodeToString(xml, Base64.NO_WRAP));
        }
        finish(error == null ? -1 : 0, result);
    }

    private static final class ObservationFailure extends Exception {
        private static final long serialVersionUID = 1L;
        final String code;
        ObservationFailure(String code) { this.code = code; }
    }

    private static final class LimitedWriter extends Writer {
        private final StringBuilder value = new StringBuilder();
        @Override public void write(char[] chars, int offset, int length) throws IOException {
            if (value.length() + length > MAX_XML_BYTES) {
                throw new IOException("hierarchy size limit");
            }
            value.append(chars, offset, length);
        }
        @Override public void flush() { }
        @Override public void close() { }
        @Override public String toString() { return value.toString(); }
    }
}

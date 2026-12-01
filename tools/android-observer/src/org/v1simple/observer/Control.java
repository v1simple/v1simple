package org.v1simple.observer;

import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.Instrumentation;
import android.app.UiAutomation;
import android.graphics.Rect;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Base64;
import android.view.accessibility.AccessibilityNodeInfo;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** Explicit single-action controller. Observer remains a separate read-only component. */
public final class Control extends Instrumentation {
    private static final String[] KEYS = {"package", "resource-id", "text", "content-desc", "class", "bounds"};
    private final AtomicBoolean completed = new AtomicBoolean();
    private final Object dispatchLock = new Object();
    private String request = "";
    private String action = "";
    private JSONObject expected;
    private volatile String observedBase64 = "";
    private volatile boolean actionAttempted;
    private volatile String accepted = "unknown";
    private volatile String targetEnabled = "unknown";
    private volatile String targetVisible = "unknown";
    private volatile String targetClickable = "unknown";
    private volatile String targetLongClickable = "unknown";
    private volatile long beforeNs;
    private volatile long actionStartNs;
    private volatile long actionEndNs;
    private long startedNs;
    private long deadlineNs;
    private int timeoutMs;
    private int nodeCount;
    private int matches;
    private AccessibilityNodeInfo candidate;

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        try {
            request = args == null ? "" : args.getString("request", "");
            action = args == null ? "" : args.getString("action", "");
            timeoutMs = Integer.parseInt(args == null ? "0" : args.getString("timeout_ms", "0"));
            String encoded = args == null ? "" : args.getString("target_base64", "");
            if (!request.matches("[a-f0-9]{32}") || !args.getString("control_protocol", "").equals("2")
                    || (!action.equals("click") && !action.equals("long_click"))
                    || timeoutMs < 100 || timeoutMs > 10000
                    || encoded.length() > 65536) {
                throw new IllegalArgumentException();
            }
            expected = new JSONObject(new String(Base64.decode(encoded, Base64.NO_WRAP), StandardCharsets.UTF_8));
            if (expected.length() != KEYS.length) {
                throw new IllegalArgumentException();
            }
            for (String key : KEYS) {
                if (!(expected.get(key) instanceof String) || expected.getString(key).length() > 8192) {
                    throw new IllegalArgumentException();
                }
            }
            String pkg = expected.getString("package");
            if (!pkg.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+")
                    || !expected.getString("resource-id").startsWith(pkg + ":id/")) {
                throw new IllegalArgumentException();
            }
        } catch (Exception failure) {
            report("invalid_arguments");
            return;
        }
        start();
    }

    @Override public void onStart() {
        startedNs = SystemClock.elapsedRealtimeNanos();
        deadlineNs = startedNs + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        ScheduledExecutorService watchdog = Executors.newSingleThreadScheduledExecutor();
        watchdog.schedule(() -> report("deadline_exceeded"), timeoutMs, TimeUnit.MILLISECONDS);
        try {
            UiAutomation automation = getUiAutomation(UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            if (automation == null) {
                throw new ControlFailure("automation_unavailable");
            }
            AccessibilityServiceInfo info = automation.getServiceInfo();
            info.flags |= AccessibilityServiceInfo.FLAG_REPORT_VIEW_IDS
                    | AccessibilityServiceInfo.FLAG_INCLUDE_NOT_IMPORTANT_VIEWS;
            automation.setServiceInfo(info);
            if (Build.VERSION.SDK_INT >= 34) {
                automation.clearCache();
            }
            AccessibilityNodeInfo root;
            while (true) {
                checkDeadline();
                root = automation.getRootInActiveWindow();
                if (root != null) {
                    break;
                }
                SystemClock.sleep(16);
            }
            int windowId = root.getWindowId();
            try {
                if (!expected.getString("package").equals(string(root.getPackageName()))) {
                    throw new ControlFailure("foreground_package_changed");
                }
                find(root, 0);
            } finally {
                recycle(root);
            }
            if (matches != 1 || candidate == null) {
                throw new ControlFailure("target_not_unique");
            }
            checkDeadline();
            // Refresh the actual selected node, not a coordinate or a cached old tree.
            if (!candidate.refresh() || candidate.getWindowId() != windowId) {
                throw new ControlFailure("target_changed");
            }
            JSONObject actual = describe(candidate);
            for (String key : KEYS) {
                if (!expected.getString(key).equals(actual.getString(key))) {
                    throw new ControlFailure("target_changed");
                }
            }
            Rect bounds = new Rect();
            candidate.getBoundsInScreen(bounds);
            targetEnabled = Boolean.toString(candidate.isEnabled());
            targetVisible = Boolean.toString(candidate.isVisibleToUser());
            targetClickable = Boolean.toString(candidate.isClickable());
            targetLongClickable = Boolean.toString(candidate.isLongClickable());
            boolean actionable = action.equals("click") ? candidate.isClickable() : candidate.isLongClickable();
            if (!candidate.isEnabled() || !candidate.isVisibleToUser() || !actionable
                    || candidate.isPassword() || bounds.left < 0 || bounds.top < 0 || bounds.isEmpty()) {
                throw new ControlFailure("target_not_actionable");
            }
            // An active-window transition after traversal must not authorize an old node.
            if (Build.VERSION.SDK_INT >= 34) {
                automation.clearCache();
            }
            root = automation.getRootInActiveWindow();
            try {
                if (root == null || root.getWindowId() != windowId
                        || !expected.getString("package").equals(string(root.getPackageName()))) {
                    throw new ControlFailure("foreground_window_changed");
                }
            } finally {
                if (root != null) {
                    recycle(root);
                }
            }
            observedBase64 = Base64.encodeToString(actual.toString().getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
            beforeNs = SystemClock.elapsedRealtimeNanos();
            synchronized (dispatchLock) {
                checkDeadline();
                actionStartNs = SystemClock.elapsedRealtimeNanos();
                actionAttempted = true;
            }
            // Exactly one invocation. No gesture fallback, retry, or application-state verdict.
            int actionId = action.equals("click") ? AccessibilityNodeInfo.ACTION_CLICK
                    : AccessibilityNodeInfo.ACTION_LONG_CLICK;
            boolean handled = candidate.performAction(actionId);
            actionEndNs = SystemClock.elapsedRealtimeNanos();
            accepted = Boolean.toString(handled);
            report(null);
        } catch (ControlFailure failure) {
            report(failure.code);
        } catch (Exception failure) {
            report(actionAttempted ? "action_outcome_uncertain" : "control_failed");
        } finally {
            if (candidate != null) {
                recycle(candidate);
            }
            watchdog.shutdownNow();
        }
    }

    private void find(AccessibilityNodeInfo node, int depth) throws Exception {
        checkDeadline();
        if (++nodeCount > 5000 || depth > 128) {
            throw new ControlFailure("hierarchy_limit_exceeded");
        }
        if (expected.getString("package").equals(string(node.getPackageName()))
                && expected.getString("resource-id").equals(string(node.getViewIdResourceName()))) {
            if (++matches == 1) {
                candidate = copy(node);
            }
        }
        int children = node.getChildCount();
        for (int index = 0; index < children; index++) {
            checkDeadline();
            AccessibilityNodeInfo child = node.getChild(index);
            if (child == null) {
                throw new ControlFailure("hierarchy_changed");
            }
            try {
                find(child, depth + 1);
            } finally {
                recycle(child);
            }
        }
        if (children != node.getChildCount()) {
            throw new ControlFailure("hierarchy_changed");
        }
    }

    private static JSONObject describe(AccessibilityNodeInfo node) throws Exception {
        JSONObject target = new JSONObject();
        target.put("package", string(node.getPackageName()));
        target.put("resource-id", string(node.getViewIdResourceName()));
        target.put("text", string(node.getText()));
        target.put("content-desc", string(node.getContentDescription()));
        target.put("class", string(node.getClassName()));
        Rect bounds = new Rect();
        node.getBoundsInScreen(bounds);
        target.put("bounds", "[" + bounds.left + "," + bounds.top + "][" + bounds.right + "," + bounds.bottom + "]");
        return target;
    }

    private void checkDeadline() throws ControlFailure {
        if (completed.get() || SystemClock.elapsedRealtimeNanos() >= deadlineNs) {
            throw new ControlFailure("deadline_exceeded");
        }
    }

    private void report(String error) {
        synchronized (dispatchLock) {
            if (!completed.compareAndSet(false, true)) {
                return;
            }
        }
        Bundle result = new Bundle();
        result.putString("request", request);
        result.putString("control_protocol", "2");
        result.putString("control_version", "1.1");
        result.putString("control_action", action);
        result.putString("device_start_ns", Long.toString(startedNs));
        result.putString("before_ns", Long.toString(beforeNs));
        result.putString("action_start_ns", Long.toString(actionStartNs));
        result.putString("action_end_ns", Long.toString(actionEndNs));
        result.putString("device_end_ns", Long.toString(SystemClock.elapsedRealtimeNanos()));
        result.putString("action_attempted", Boolean.toString(actionAttempted));
        result.putString("accepted", accepted);
        result.putString("target_base64", observedBase64);
        result.putString("target_enabled", targetEnabled);
        result.putString("target_visible", targetVisible);
        result.putString("target_clickable", targetClickable);
        result.putString("target_long_clickable", targetLongClickable);
        if (error != null) {
            result.putString("control_error", error);
        }
        finish(error == null ? -1 : 0, result);
    }

    private static String string(CharSequence value) { return value == null ? "" : value.toString(); }
    @SuppressWarnings("deprecation")
    private static AccessibilityNodeInfo copy(AccessibilityNodeInfo node) { return AccessibilityNodeInfo.obtain(node); }
    @SuppressWarnings("deprecation")
    private static void recycle(AccessibilityNodeInfo node) { node.recycle(); }
    private static final class ControlFailure extends Exception {
        private static final long serialVersionUID = 1L;
        final String code;
        ControlFailure(String code) { this.code = code; }
    }
}

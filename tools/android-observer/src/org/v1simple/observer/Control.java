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
import android.view.accessibility.AccessibilityWindowInfo;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.ViewConfiguration;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONArray;
import org.json.JSONObject;

/** Explicit single-action controller. Observer remains a separate read-only component. */
public final class Control extends Instrumentation {
    private static final String[] KEYS = {"package", "resource-id", "text", "content-desc", "class", "bounds"};
    private final AtomicBoolean completed = new AtomicBoolean();
    private final Object dispatchLock = new Object();
    private String request = "";
    private String action = "";
    private JSONObject expected;
    private JSONArray path;
    private JSONObject selector;
    private JSONArray context;
    private AccessibilityNodeInfo[] contextNodes;
    private int[] contextMatches;
    private String targetRole = "";
    private volatile int downAttempts;
    private volatile int upAttempts;
    private volatile String downAccepted = "unknown";
    private volatile String upAccepted = "unknown";
    private volatile long downStartNs;
    private volatile long downEndNs;
    private volatile long upStartNs;
    private volatile long upEndNs;
    private volatile long downUptimeMs;
    private volatile long upUptimeMs;
    private int displayId = -1;
    private int touchX;
    private int touchY;
    private boolean contextValidated;
    private boolean positiveContextClick;
    private boolean checkedContextClick;
    private int checkedContextCacheClearCount;
    private int checkedContextBlankCount;
    private int choiceCount;
    private int targetSteps;
    private int guardSteps = -1;
    private boolean rowScoped;
    private boolean showOnScreen;
    private JSONObject showScrollSelector;
    private volatile boolean showScopeValidated;
    private volatile int showCacheClearCount;
    private String showRootBounds = "";
    private JSONObject rowTargetSelector;
    private JSONArray rowCheckables;
    private volatile boolean rowScopeValidated;
    private volatile int rowCheckableCount;
    private volatile int rowCacheClearCount;
    private int actionId;
    private volatile String observedBase64 = "";
    private volatile boolean actionAttempted;
    private volatile String accepted = "unknown";
    private volatile String targetEnabled = "unknown";
    private volatile String targetVisible = "unknown";
    private volatile String targetClickable = "unknown";
    private volatile String targetLongClickable = "unknown";
    private volatile String targetCheckable = "unknown";
    private volatile String targetChecked = "unknown";
    private volatile String targetScrollable = "unknown";
    private volatile String targetEditable = "unknown";
    private volatile String targetPassword = "unknown";
    private volatile int setTextCacheClearCount;
    private volatile String guardChecked = "unknown";
    private volatile String targetActions = "";
    private volatile long beforeNs;
    private volatile long actionStartNs;
    private volatile long actionEndNs;
    private long startedNs;
    private long deadlineNs;
    private int timeoutMs;
    private int nodeCount;
    private int matches;
    private AccessibilityNodeInfo anchor;
    private AccessibilityNodeInfo target;
    private AccessibilityNodeInfo guard;
    private final List<AccessibilityNodeInfo> ancestors = new ArrayList<>();
    private final int[] eventAttempts = new int[4];
    private final String[] eventAccepted = {"unknown", "unknown", "unknown", "unknown"};
    private final long[] eventStartNs = new long[4];
    private final long[] eventEndNs = new long[4];
    private final long[] eventUptimeMs = new long[4];
    private int doubleTapTimeoutMs;
    private long interTapGapMs;
    private String areaRootBounds = "";

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        try {
            request = args == null ? "" : args.getString("request", "");
            action = args == null ? "" : args.getString("action", "");
            timeoutMs = Integer.parseInt(args == null ? "0" : args.getString("timeout_ms", "0"));
            String encoded = args == null ? "" : args.getString("target_base64", "");
            actionId = action.equals("click") ? 16 : action.equals("long_click") ? 32
                    : action.equals("set_progress") ? 16908349 : action.equals("set_text") ? 2097152 : action.equals("scroll_forward") ? 4096
                    : action.equals("scroll_backward") ? 8192 : action.equals("show_on_screen") ? 16908342 : 0;
            if (!request.matches("[a-f0-9]{32}") || !args.getString("control_protocol", "").equals("4")
                    || (actionId == 0 && !action.equals("validated_touch") && !action.equals("validated_area_double_tap"))
                    || timeoutMs < 100 || timeoutMs > 10000 || encoded.length() > 65536) {
                throw new IllegalArgumentException();
            }
            expected = new JSONObject(new String(Base64.decode(encoded, Base64.NO_WRAP), StandardCharsets.UTF_8));
            showOnScreen = action.equals("show_on_screen");
            positiveContextClick = (action.equals("click") || action.equals("set_text")) && expected.has("context_root");
            if (expected.length() != (action.equals("validated_area_double_tap") || positiveContextClick ? 13 : 12)
                    + (action.equals("set_text") ? 1 : 0) + (expected.has("row_target_selector") ? 3 : 0)
                    + (expected.has("context_mode") ? 1 : 0) + (action.equals("show_on_screen") ? 2 : 0)) {
                throw new IllegalArgumentException();
            }
            if (showOnScreen) {
                java.util.Set<String> keys = new java.util.HashSet<>();
                java.util.Iterator<String> names = expected.keys();
                while (names.hasNext()) { keys.add(names.next()); }
                if (!ShowOnScreenPolicy.schema(keys) || Build.VERSION.SDK_INT < 34
                        || !expected.has("show_scroll_selector") || !expected.has("show_root")
                        || expected.has("row_target_selector") || expected.has("context_mode")
                        || expected.has("context_root") || expected.has("area_root") || expected.has("replacement_text")) {
                    throw new IllegalArgumentException();
                }
            } else if (expected.has("show_scroll_selector") || expected.has("show_root")) {
                throw new IllegalArgumentException();
            }
            checkedContextClick = expected.has("context_mode");
            if (checkedContextClick && (Build.VERSION.SDK_INT < 34 || !action.equals("click")
                    || !positiveContextClick || expected.has("row_target_selector")
                    || !(expected.get("context_mode") instanceof String)
                    || !expected.getString("context_mode").equals("checked_context"))) {
                throw new IllegalArgumentException();
            }
            selector = expected.getJSONObject("selector");
            if (selector.length() < 1 || selector.length() > 10) { throw new IllegalArgumentException(); }
            java.util.Iterator<String> selectorKeys = selector.keys();
            while (selectorKeys.hasNext()) {
                String key = selectorKeys.next();
                boolean booleanKey = key.equals("enabled") || key.equals("clickable") || key.equals("checked")
                        || key.equals("selected") || key.equals("visible");
                boolean stringKey = key.equals("text") || key.equals("resource_id") || key.equals("content_desc")
                        || key.equals("package") || key.equals("class_name");
                if ((!booleanKey && !stringKey) || (booleanKey && !(selector.get(key) instanceof Boolean))
                        || (stringKey && (!(selector.get(key) instanceof String)
                        || selector.getString(key).length() > 8192))) { throw new IllegalArgumentException(); }
            }
            path = expected.getJSONArray("path");
            targetSteps = expected.getInt("target_steps");
            if (path.length() < 1 || path.length() > 17 || targetSteps < 0 || targetSteps >= path.length()
                    || !(expected.get("clickable_ancestor") instanceof Boolean)
                    || (expected.getBoolean("clickable_ancestor") && !action.equals("click") && !action.equals("long_click"))
                    || (!expected.getBoolean("clickable_ancestor") && targetSteps != 0)) {
                throw new IllegalArgumentException();
            }
            String pkg = path.getJSONObject(0).getString("package");
            if (!pkg.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+")
                    || !path.getJSONObject(0).getString("resource-id")
                            .matches("[A-Za-z][A-Za-z0-9_.]*:id/[A-Za-z0-9_]+")) {
                throw new IllegalArgumentException();
            }
            for (int i = 0; i < path.length(); i++) {
                validateDescription(path.getJSONObject(i), pkg);
            }
            if (!(expected.get("checkable_target") instanceof Boolean)
                    || (expected.getBoolean("checkable_target")
                    && (!action.equals("click") || expected.isNull("expected_checked")))) {
                throw new IllegalArgumentException();
            }
            if (showOnScreen) {
                if (!(expected.get("expected_checked") instanceof Boolean) || expected.getInt("guard_steps") != -1
                        || !expected.isNull("guard") || expected.getBoolean("checkable_target")) {
                    throw new IllegalArgumentException();
                }
            } else if (!expected.isNull("expected_checked")) {
                if ((!action.equals("click") && !action.equals("validated_touch")) || !(expected.get("expected_checked") instanceof Boolean)) {
                    throw new IllegalArgumentException();
                }
                guardSteps = expected.getInt("guard_steps");
                if (guardSteps < 0 || guardSteps >= path.length()) {
                    throw new IllegalArgumentException();
                }
                validateDescription(expected.getJSONObject("guard"), pkg);
            } else if (!expected.isNull("guard_steps") || !expected.isNull("guard")) {
                throw new IllegalArgumentException();
            }
            if (showOnScreen) {
                showScrollSelector = expected.getJSONObject("show_scroll_selector");
                JSONObject first = path.getJSONObject(0);
                if (!ShowOnScreenPolicy.target(Build.VERSION.SDK_INT, first.getString("class"),
                        selector.optBoolean("enabled"), true, expected.getBoolean("expected_checked"),
                        selector.opt("checked") instanceof Boolean && selector.getBoolean("checked"), false, true)
                        || !(selector.opt("checked") instanceof Boolean) || !(selector.opt("visible") instanceof Boolean)
                        || !selector.optString("package").equals(pkg)
                        || !selector.optString("resource_id").equals(first.getString("resource-id"))
                        || !selector.optString("class_name").equals(first.getString("class"))
                        || path.length() < 2 || targetSteps != 0 || expected.getBoolean("clickable_ancestor")
                        || !showScrollShape(showScrollSelector, pkg)
                        || !path.getJSONObject(path.length()-1).getString("class").equals("android.widget.ScrollView")
                        || !path.getJSONObject(path.length()-1).getString("resource-id").equals(showScrollSelector.getString("resource_id"))) {
                    throw new IllegalArgumentException();
                }
                for (int i=0;i<path.length()-1;i++) {
                    if (path.getJSONObject(i).getString("class").equals("android.widget.ScrollView")) {
                        throw new IllegalArgumentException();
                    }
                }
                validateDescription(expected.getJSONObject("show_root"), pkg);
            }
            rowScoped = expected.has("row_target_selector");
            if (rowScoped) {
                rowTargetSelector = expected.getJSONObject("row_target_selector");
                rowCheckables = expected.getJSONArray("row_checkables");
                validateSelector(rowTargetSelector);
                if (Build.VERSION.SDK_INT < 34 || !action.equals("click")
                        || !expected.getBoolean("checkable_target") || expected.isNull("expected_checked")
                        || expected.getBoolean("clickable_ancestor") || targetSteps != 0
                        || guardSteps != path.length()-1 || guardSteps < 1
                        || !path.getJSONObject(guardSteps).getString("class").equals("android.widget.TableRow")
                        || !selector.optString("class_name").equals("android.widget.TextView")
                        || selector.optString("text").trim().isEmpty() || !selector.optBoolean("visible") || !selector.optBoolean("enabled")
                        || !rowTargetSelector.optString("package").equals(pkg) || rowTargetSelector.optString("resource_id").isEmpty()
                        || !(rowTargetSelector.optString("class_name").equals("android.widget.Switch")
                            || rowTargetSelector.optString("class_name").equals("android.widget.CheckBox"))
                        || !rowTargetSelector.optBoolean("visible") || !rowTargetSelector.optBoolean("enabled")
                        || !rowTargetSelector.optBoolean("clickable") || !(rowTargetSelector.opt("checked") instanceof Boolean)
                        || rowTargetSelector.getBoolean("checked") != expected.getBoolean("expected_checked")
                        || rowCheckables.length() < 1 || rowCheckables.length() > 8) {
                    throw new IllegalArgumentException();
                }
                for (int i=0;i<guardSteps;i++) {
                    if (path.getJSONObject(i).getString("class").equals("android.widget.TableRow")) { throw new IllegalArgumentException(); }
                }
                for (int i=0;i<rowCheckables.length();i++) {
                    JSONObject item=rowCheckables.getJSONObject(i);
                    if (item.length()!=2 || !(item.get("checked") instanceof Boolean)) { throw new IllegalArgumentException(); }
                    validateDescription(item.getJSONObject("description"),pkg);
                }
                validateDescription(expected.getJSONObject("row_root"),pkg);
            } else if (expected.has("row_checkables") || expected.has("row_root")) { throw new IllegalArgumentException(); }
            context = expected.getJSONArray("context");
            if ((rowScoped || showOnScreen) && context.length()!=0) { throw new IllegalArgumentException(); }
            contextNodes = new AccessibilityNodeInfo[context.length()];
            contextMatches = new int[context.length()];
            if (action.equals("set_text")) {
                if (Build.VERSION.SDK_INT < 34 || !positiveContextClick
                        || !(expected.get("replacement_text") instanceof String)
                        || !selector.optString("class_name").equals("android.widget.EditText")
                        || !path.getJSONObject(0).getString("class").equals("android.widget.EditText")
                        || !selector.optString("text").equals(path.getJSONObject(0).getString("text"))) {
                    throw new IllegalArgumentException();
                }
                String replacement = expected.getString("replacement_text");
                if (replacement.length() < 1 || replacement.length() > 128
                        || replacement.equals(path.getJSONObject(0).getString("text"))) {
                    throw new IllegalArgumentException();
                }
                for (int i=0;i<replacement.length();i++) {
                    if (replacement.charAt(i)<0x20 || replacement.charAt(i)>0x7e) { throw new IllegalArgumentException(); }
                }
            }
            if (action.equals("validated_touch") || action.equals("validated_area_double_tap") || positiveContextClick) {
                boolean area = action.equals("validated_area_double_tap");
                boolean positive = area || positiveContextClick;
                if (context.length() < (positive ? 2 : 3) || context.length() > (positive ? 8 : 17)
                        || guardSteps != (positive ? -1 : 0)
                        || expected.getBoolean("checkable_target") || expected.getBoolean("clickable_ancestor")) {
                    throw new IllegalArgumentException();
                }
                if (positive) {
                    if (!expected.isNull("choice_parent") || targetSteps != 0
                            || !selector.optBoolean("visible") || (area && !selector.has("class_name"))
                            || (positiveContextClick && selector.optString("text").trim().isEmpty())
                            || !selector.optString("package").equals(pkg)
                            || !selector.optString("resource_id").equals(path.getJSONObject(0).getString("resource-id"))) {
                        throw new IllegalArgumentException();
                    }
                    validateDescription(expected.getJSONObject(area ? "area_root" : "context_root"), pkg);
                } else { validateDescription(expected.getJSONObject("choice_parent"), pkg); }
                int blankCount = 0;
                int positiveCount = 0;
                for (int i = 0; i < context.length(); i++) {
                    JSONObject item = context.getJSONObject(i);
                    if (item.length() != 4 || !(item.get("checkable") instanceof Boolean)
                            || !(item.get("checked") instanceof Boolean)) { throw new IllegalArgumentException(); }
                    validateDescription(item.getJSONObject("description"), pkg);
                    validateSelector(item.getJSONObject("selector"));
                    JSONObject selected = item.getJSONObject("selector");
                    boolean blank = checkedContextClick && selected.optString("text").isEmpty();
                    if (positive && (!item.getJSONObject("selector").optString("package").equals(pkg)
                            || item.getJSONObject("selector").optString("resource_id").isEmpty()
                            || (!blank && item.getJSONObject("selector").optString("text").trim().isEmpty())
                            || !item.getJSONObject("selector").optBoolean("visible"))) {
                        throw new IllegalArgumentException();
                    }
                    if (blank) {
                        JSONObject description = item.getJSONObject("description");
                        if (!selected.has("text") || !(selected.opt("checked") instanceof Boolean)
                                || selected.getBoolean("checked") != item.getBoolean("checked")
                                || !description.getString("text").equals(selected.getString("text"))
                                || !description.getString("class").equals(selected.optString("class_name"))
                                || !description.getString("resource-id").equals(selected.optString("resource_id"))
                                || !CheckedContextPolicy.blank(selected.getString("text"), selected.optString("class_name"),
                                    selected.opt("checked") instanceof Boolean, selected.optBoolean("visible"),
                                    selected.optBoolean("enabled"), item.getBoolean("checkable"))) {
                            throw new IllegalArgumentException();
                        }
                        blankCount++;
                    } else { positiveCount++; }
                }
                if (checkedContextClick && !CheckedContextPolicy.complete(context.length(), blankCount, positiveCount, context.length())) {
                    throw new IllegalArgumentException();
                }
            } else if (context.length() != 0 || !expected.isNull("choice_parent")) {
                throw new IllegalArgumentException();
            }
            targetRole = action.equals("validated_area_double_tap") ? "noninteractive_area"
                    : action.equals("validated_touch") ? "choice" : expected.getBoolean("checkable_target")
                    ? "checkable" : targetSteps > 0 ? "ancestor" : "anchor";
            if (action.equals("set_progress")) {
                JSONObject range = expected.getJSONObject("range");
                double value = expected.getDouble("value");
                if (range.length() != 4 || !Double.isFinite(value)
                        || !Double.isFinite(range.getDouble("min")) || !Double.isFinite(range.getDouble("max"))
                        || !Double.isFinite(range.getDouble("current"))
                        || range.getInt("type") < 0 || range.getInt("type") > 2
                        || range.getDouble("current") < range.getDouble("min")
                        || range.getDouble("current") > range.getDouble("max")
                        || value < range.getDouble("min") || value > range.getDouble("max")
                        || (range.getInt("type") == 0 && value != Math.rint(value))
                        || Double.compare(Double.parseDouble(Float.toString((float) value)), value) != 0) {
                    throw new IllegalArgumentException();
                }
            } else if (!expected.isNull("range") || !expected.isNull("value")) {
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
            if (action.equals("validated_touch") || action.equals("validated_area_double_tap") || positiveContextClick || rowScoped || showOnScreen) {
                info.flags |= AccessibilityServiceInfo.FLAG_RETRIEVE_INTERACTIVE_WINDOWS;
            }
            automation.setServiceInfo(info);
            if (Build.VERSION.SDK_INT >= 34) {
                boolean cleared = automation.clearCache();
                if (action.equals("set_text") || rowScoped || checkedContextClick || showOnScreen) {
                    if (!cleared) { throw new ControlFailure("cache_clear_failed"); }
                    if (action.equals("set_text")) { setTextCacheClearCount++; }
                    if (rowScoped) { rowCacheClearCount++; }
                    if (checkedContextClick) { checkedContextCacheClearCount++; }
                    if (showOnScreen) { showCacheClearCount++; }
                }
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
            String pkg = path.getJSONObject(0).getString("package");
            try {
                if (!pkg.equals(string(root.getPackageName()))) {
                    throw new ControlFailure("foreground_package_changed");
                }
                findAnchor(root, 0);
            } finally {
                recycle(root);
            }
            if (matches != 1 || anchor == null) {
                throw new ControlFailure("target_not_unique");
            }
            ancestors.add(anchor);
            for (int i = 0; i < path.length(); i++) {
                checkDeadline();
                AccessibilityNodeInfo node = ancestors.get(i);
                if (showOnScreen && i < path.length()-1) { validateShowLogicalNode(node, path.getJSONObject(i), windowId); }
                else { validateNode(node, path.getJSONObject(i), windowId); }
                if (i < targetSteps && expected.getBoolean("clickable_ancestor")
                        && (action.equals("long_click") ? node.isLongClickable() : node.isClickable())) {
                    throw new ControlFailure("ancestor_relationship_changed");
                }
                if (i + 1 < path.length()) {
                    AccessibilityNodeInfo parent = node.getParent();
                    if (parent == null) {
                        throw new ControlFailure("ancestor_relationship_changed");
                    }
                    ancestors.add(parent);
                }
            }
            target = ancestors.get(targetSteps);
            if (showOnScreen) { validateShowScope(automation, windowId, false); }
            if (rowScoped) { validateRowScope(automation, windowId, false); }
            else if (guardSteps >= 0) {
                for (int i = 0; i <= guardSteps; i++) {
                    if (i > 0) {
                        AccessibilityNodeInfo parent = ancestors.get(i).getParent();
                        boolean boundary = parent == null || ancestors.get(i).isScrollable();
                        if (parent != null) { recycle(parent); }
                        if (boundary) { throw new ControlFailure("checked_guard_relationship_changed"); }
                    }
                    List<AccessibilityNodeInfo> found = new ArrayList<>();
                    try {
                        collectCheckable(ancestors.get(i), 0, found);
                        if (!found.isEmpty()) {
                            if (i != guardSteps || found.size() != 1) {
                                throw new ControlFailure("checked_guard_relationship_changed");
                            }
                            guard = copy(found.get(0));
                            validateNode(guard, expected.getJSONObject("guard"), windowId);
                            break;
                        }
                    } finally {
                        for (AccessibilityNodeInfo node : found) {
                            recycle(node);
                        }
                    }
                }
                if (guard == null) {
                    throw new ControlFailure("checked_guard_unavailable");
                }
            }
            if (expected.getBoolean("checkable_target") || action.equals("validated_touch")) {
                if (guard == null) { throw new ControlFailure("checked_guard_unavailable"); }
                target = guard;
            }
            if (Build.VERSION.SDK_INT >= 34) {
                boolean cleared = automation.clearCache();
                if (action.equals("set_text") || rowScoped || checkedContextClick || showOnScreen) {
                    if (!cleared) { throw new ControlFailure("cache_clear_failed"); }
                    if (action.equals("set_text")) { setTextCacheClearCount++; }
                    if (rowScoped) { rowCacheClearCount++; }
                    if (checkedContextClick) { checkedContextCacheClearCount++; }
                    if (showOnScreen) { showCacheClearCount++; }
                }
            }
            root = automation.getRootInActiveWindow();
            try {
                if (root == null || root.getWindowId() != windowId || !pkg.equals(string(root.getPackageName()))) {
                    throw new ControlFailure("foreground_window_changed");
                }
            } finally {
                if (root != null) {
                    recycle(root);
                }
            }
            // Refresh state after window checks and immediately before the single input.
            for (int i = 0; i < ancestors.size(); i++) {
                if (showOnScreen && i < path.length()-1) { validateShowLogicalNode(ancestors.get(i), path.getJSONObject(i), windowId); }
                else { validateNode(ancestors.get(i), path.getJSONObject(i), windowId); }
            }
            if (!matchesSelector(anchor)) { throw new ControlFailure("target_changed"); }
            if (showOnScreen) { validateShowScope(automation, windowId, true); }
            if (rowScoped) { validateRowScope(automation, windowId, true); }
            if (action.equals("validated_touch")) { validateChoiceContext(windowId); }
            if (action.equals("validated_area_double_tap")) { validateAreaContext(automation, windowId); }
            if (positiveContextClick) { validatePositiveContext(automation, windowId, "context_root"); }
            if (guard != null) {
                validateNode(guard, expected.getJSONObject("guard"), windowId);
                guardChecked = Boolean.toString(guard.isChecked());
                if (!guard.isCheckable() || guard.isChecked() != expected.getBoolean("expected_checked")) {
                    throw new ControlFailure("checked_guard_changed");
                }
            }
            validateAction(target);
            observedBase64 = Base64.encodeToString(expected.toString().getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
            beforeNs = SystemClock.elapsedRealtimeNanos();
            if (action.equals("validated_area_double_tap")) {
                dispatchDoubleTap(automation);
            } else if (action.equals("validated_touch")) {
                // The watchdog cannot finish the instrumentation between down and finally-up.
                synchronized (dispatchLock) {
                    checkDeadline();
                    actionStartNs = SystemClock.elapsedRealtimeNanos();
                    actionAttempted = true;
                    downUptimeMs = SystemClock.uptimeMillis();
                    MotionEvent down = MotionEvent.obtain(downUptimeMs, downUptimeMs, MotionEvent.ACTION_DOWN,
                            touchX, touchY, 0);
                    down.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                    try {
                        downStartNs = SystemClock.elapsedRealtimeNanos();
                        downAttempts++;
                        downAccepted = Boolean.toString(automation.injectInputEvent(down, true));
                    } finally {
                        downEndNs = SystemClock.elapsedRealtimeNanos();
                        down.recycle();
                        // Exactly one UP cleanup, even when DOWN is rejected or throws.
                        upUptimeMs = SystemClock.uptimeMillis();
                        MotionEvent up = MotionEvent.obtain(downUptimeMs, upUptimeMs, MotionEvent.ACTION_UP,
                                touchX, touchY, 0);
                        up.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                        try {
                            upStartNs = SystemClock.elapsedRealtimeNanos();
                            upAttempts++;
                            upAccepted = Boolean.toString(automation.injectInputEvent(up, true));
                        } finally {
                            upEndNs = SystemClock.elapsedRealtimeNanos();
                            up.recycle();
                            actionEndNs = SystemClock.elapsedRealtimeNanos();
                        }
                    }
                    accepted = Boolean.toString(downAccepted.equals("true") && upAccepted.equals("true"));
                    checkDeadline();
                }
            } else {
                synchronized (dispatchLock) {
                    checkDeadline();
                    actionStartNs = SystemClock.elapsedRealtimeNanos();
                    actionAttempted = true;
                }
                Bundle arguments = null;
                if (action.equals("set_progress")) {
                    arguments = new Bundle();
                    arguments.putFloat(AccessibilityNodeInfo.ACTION_ARGUMENT_PROGRESS_VALUE, (float) expected.getDouble("value"));
                }
                if (action.equals("set_text")) {
                    arguments = new Bundle();
                    arguments.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE,
                            expected.getString("replacement_text"));
                }
                // One invocation only. No gesture fallback, retry, or application verdict.
                accepted = Boolean.toString(target.performAction(actionId, arguments));
                actionEndNs = SystemClock.elapsedRealtimeNanos();
            }
            report(null);
        } catch (ControlFailure failure) {
            report(failure.code);
        } catch (Exception failure) {
            report(actionAttempted ? "action_outcome_uncertain" : "control_failed");
        } finally {
            if (contextNodes != null) {
                for (AccessibilityNodeInfo node : contextNodes) { if (node != null) { recycle(node); } }
            }
            if (guard != null) {
                recycle(guard);
            }
            for (AccessibilityNodeInfo node : ancestors) {
                recycle(node);
            }
            if (ancestors.isEmpty() && anchor != null) {
                recycle(anchor);
            }
            watchdog.shutdownNow();
        }
    }

    private void validateAction(AccessibilityNodeInfo node) throws Exception {
        targetEnabled = Boolean.toString(node.isEnabled());
        targetVisible = Boolean.toString(node.isVisibleToUser());
        targetClickable = Boolean.toString(node.isClickable());
        targetLongClickable = Boolean.toString(node.isLongClickable());
        targetCheckable = Boolean.toString(node.isCheckable());
        targetChecked = Boolean.toString(node.isChecked());
        targetScrollable = Boolean.toString(node.isScrollable());
        targetEditable = Boolean.toString(node.isEditable());
        targetPassword = Boolean.toString(node.isPassword());
        boolean supported = false;
        StringBuilder actions = new StringBuilder();
        for (AccessibilityNodeInfo.AccessibilityAction item : node.getActionList()) {
            if (actions.length() > 0) { actions.append(','); }
            actions.append(item.getId());
            if (item.getId() == actionId) { supported = true; }
        }
        targetActions = actions.toString();
        if ((showOnScreen && !ShowOnScreenPolicy.target(Build.VERSION.SDK_INT, string(node.getClassName()),
                node.isEnabled(), node.isCheckable(), node.isChecked(), expected.getBoolean("expected_checked"),
                node.isPassword(), supported))
                || (action.equals("click") && (!node.isClickable() || (positiveContextClick && !supported)
                || (expected.getBoolean("checkable_target") && (!node.isCheckable() || !supported))))
                || (action.equals("long_click") && (!node.isLongClickable()
                    || (expected.getBoolean("clickable_ancestor") && !supported)))
                || (action.startsWith("scroll_") && (!node.isScrollable() || !supported))
                || (action.equals("set_progress") && !supported)
                || (action.equals("set_text") && (!supported || !node.isEditable() || node.isPassword()
                    || node.isCheckable() || !string(node.getClassName()).equals("android.widget.EditText")))
                || (action.equals("validated_touch") && !node.isCheckable())
                || (action.equals("validated_area_double_tap") && (node.isClickable() || node.isLongClickable()
                    || node.getActionList().contains(AccessibilityNodeInfo.AccessibilityAction.ACTION_CLICK)
                    || node.getActionList().contains(AccessibilityNodeInfo.AccessibilityAction.ACTION_LONG_CLICK)))) {
            throw new ControlFailure("action_not_supported");
        }
        if (action.equals("set_progress")) {
            AccessibilityNodeInfo.RangeInfo info = node.getRangeInfo();
            JSONObject range = expected.getJSONObject("range");
            if (info == null || info.getType() != range.getInt("type")
                    || !sameFloat(info.getMin(), range.getDouble("min"))
                    || !sameFloat(info.getMax(), range.getDouble("max"))
                    || !sameFloat(info.getCurrent(), range.getDouble("current"))) {
                throw new ControlFailure("range_changed");
            }
        }
    }

    private static boolean sameFloat(float actual, double expected) {
        return Float.isFinite(actual) && Double.compare(Double.parseDouble(Float.toString(actual)), expected) == 0;
    }

    private static boolean showScrollShape(JSONObject selected, String pkg) throws Exception {
        return selected.length() == 6 && selected.optString("package").equals(pkg)
                && selected.optString("resource_id").matches("[A-Za-z][A-Za-z0-9_.]*:id/[A-Za-z0-9_]+")
                && selected.optString("class_name").equals("android.widget.ScrollView")
                && selected.opt("visible") instanceof Boolean && selected.getBoolean("visible")
                && selected.opt("enabled") instanceof Boolean && selected.getBoolean("enabled")
                && selected.opt("scrollable") instanceof Boolean && selected.getBoolean("scrollable");
    }

    private boolean matchesShowScroll(AccessibilityNodeInfo node) throws Exception {
        return showLogicalIdentity(node, showScrollSelector)
                && node.isVisibleToUser() && node.isEnabled() && node.isScrollable();
    }

    private static boolean showLogicalIdentity(AccessibilityNodeInfo node, JSONObject selected) throws Exception {
        return string(node.getPackageName()).equals(selected.getString("package"))
                && string(node.getViewIdResourceName()).equals(selected.getString("resource_id"))
                && string(node.getClassName()).equals(selected.getString("class_name"));
    }

    private void validateShowLogicalNode(AccessibilityNodeInfo node, JSONObject description, int windowId) throws Exception {
        checkDeadline();
        // Only this explicit layout action admits nonvisible or clipped descendants.
        // Their exact identity/description/window must still survive a native refresh.
        if (!ShowOnScreenPolicy.logical(node.refresh(), node.getWindowId() == windowId,
                matches(node, description), node.isEnabled(), node.isPassword())) {
            throw new ControlFailure("show_target_changed");
        }
    }

    private int countShowMatches(AccessibilityNodeInfo node, int depth, boolean scroll) throws Exception {
        visit(depth);
        // Count logical IDs independently of bounds/state: a newly duplicated ID
        // cannot hide behind different clipping, visibility or checked values.
        int found = showLogicalIdentity(node, scroll ? showScrollSelector : selector) ? 1 : 0;
        int children = node.getChildCount();
        for (int i=0;i<children;i++) {
            AccessibilityNodeInfo child = node.getChild(i);
            if (child == null) { throw new ControlFailure("hierarchy_changed"); }
            try { found += countShowMatches(child, depth+1, scroll); }
            finally { recycle(child); }
        }
        if (children != node.getChildCount()) { throw new ControlFailure("hierarchy_changed"); }
        return found;
    }

    private void validateShowScope(UiAutomation automation, int windowId, boolean finalPass) throws Exception {
        AccessibilityNodeInfo root = automation.getRootInActiveWindow();
        AccessibilityNodeInfo scroll = ancestors.get(ancestors.size()-1);
        AccessibilityWindowInfo window = null;
        AccessibilityNodeInfo current = null;
        try {
            if (root == null) { throw new ControlFailure("foreground_window_changed"); }
            validateNode(root, expected.getJSONObject("show_root"), windowId);
            validateNode(scroll, path.getJSONObject(path.length()-1), windowId);
            if (!matchesShowScroll(scroll) || countShowMatches(root, 0, false) != 1
                    || countShowMatches(root, 0, true) != 1) {
                throw new ControlFailure("show_scope_changed");
            }
            for (int i=0;i<ancestors.size()-1;i++) {
                AccessibilityNodeInfo parent = ancestors.get(i).getParent();
                try {
                    if (parent == null || !parent.equals(ancestors.get(i+1))) {
                        throw new ControlFailure("show_ancestry_changed");
                    }
                } finally { if (parent != null) { recycle(parent); } }
            }
            current = copy(scroll);
            boolean reachedRoot = false;
            for (int step=0;step<128;step++) {
                checkDeadline();
                if (!current.refresh() || current.getWindowId() != windowId
                        || !string(current.getPackageName()).equals(path.getJSONObject(0).getString("package"))
                        || !current.isEnabled() || !current.isVisibleToUser() || current.isPassword()) {
                    throw new ControlFailure("show_ancestry_changed");
                }
                if (current.equals(root)) { reachedRoot = true; break; }
                AccessibilityNodeInfo parent = current.getParent();
                recycle(current); current = parent;
                if (current == null) { break; }
            }
            Rect rootBounds = new Rect(), scrollBounds = new Rect(), windowBounds = new Rect();
            root.getBoundsInScreen(rootBounds); scroll.getBoundsInScreen(scrollBounds);
            window = root.getWindow();
            if (window != null) { window.getBoundsInScreen(windowBounds); }
            if (!reachedRoot || window == null || !ShowOnScreenPolicy.window(Build.VERSION.SDK_INT,
                    window.getId() == windowId, window.getDisplayId(), window.isActive(), window.isFocused(),
                    window.getType() == AccessibilityWindowInfo.TYPE_APPLICATION,
                    windowBounds.contains(rootBounds) && rootBounds.contains(scrollBounds))) {
                throw new ControlFailure("show_window_changed");
            }
            displayId = window.getDisplayId();
            showRootBounds = expected.getJSONObject("show_root").getString("bounds");
            if (finalPass) {
                if (showCacheClearCount != 2) { throw new ControlFailure("cache_clear_failed"); }
                showScopeValidated = true;
            }
        } finally {
            if (current != null) { recycle(current); }
            if (window != null) { window.recycle(); }
            if (root != null) { recycle(root); }
        }
    }

    private void validateAreaContext(UiAutomation automation, int windowId) throws Exception {
        String cls = string(target.getClassName());
        if (!(cls.equals("android.widget.LinearLayout") || cls.equals("android.widget.RelativeLayout")
                || cls.equals("android.widget.FrameLayout") || cls.equals("android.view.ViewGroup")
                || cls.equals("androidx.constraintlayout.widget.ConstraintLayout"))) {
            throw new ControlFailure("area_target_not_supported");
        }
        validatePositiveContext(automation, windowId, "area_root");
    }

    private boolean nearestRow(AccessibilityNodeInfo node, AccessibilityNodeInfo row, int windowId) throws Exception {
        AccessibilityNodeInfo current=copy(node);
        try {
            for (int step=0;step<17;step++) {
                checkDeadline();
                if (current==null || current.getWindowId()!=windowId || !current.isEnabled() || !current.isVisibleToUser()
                        || current.isPassword() || !string(current.getPackageName()).equals(path.getJSONObject(0).getString("package"))) { return false; }
                if (string(current.getClassName()).equals("android.widget.TableRow")) { return current.equals(row); }
                if (current.isScrollable()) { return false; }
                AccessibilityNodeInfo parent=current.getParent();recycle(current);current=parent;
            }
            return false;
        } finally { if(current!=null) { recycle(current); } }
    }

    private void validateRowScope(UiAutomation automation, int windowId, boolean finalPass) throws Exception {
        AccessibilityNodeInfo row=ancestors.get(guardSteps);
        if (!string(row.getClassName()).equals("android.widget.TableRow")) { throw new ControlFailure("row_scope_changed"); }
        for (int i=0;i<guardSteps;i++) {
            AccessibilityNodeInfo node=ancestors.get(i);AccessibilityNodeInfo parent=node.getParent();
            try {
                if (string(node.getClassName()).equals("android.widget.TableRow") || node.isScrollable()
                        || parent==null || !parent.equals(ancestors.get(i+1))) { throw new ControlFailure("row_scope_changed"); }
            } finally { if(parent!=null) { recycle(parent); } }
        }
        List<AccessibilityNodeInfo> found=new ArrayList<>();AccessibilityNodeInfo picked=null;
        try {
            collectCheckable(row,0,found);rowCheckableCount=found.size();
            if (found.size()!=rowCheckables.length()) { throw new ControlFailure("row_checkables_changed"); }
            int selected=0;
            for (int i=0;i<found.size();i++) {
                AccessibilityNodeInfo node=found.get(i);JSONObject wanted=rowCheckables.getJSONObject(i);
                validateNode(node,wanted.getJSONObject("description"),windowId);
                if (!node.isCheckable() || node.isChecked()!=wanted.getBoolean("checked") || !nearestRow(node,row,windowId)) {
                    throw new ControlFailure("row_checkables_changed");
                }
                if(matchesSelector(node,rowTargetSelector)) { selected++;picked=node; }
            }
            if (selected!=1 || picked==null || picked.isChecked()!=expected.getBoolean("expected_checked")) {
                throw new ControlFailure("row_target_changed");
            }
            validateNode(picked,expected.getJSONObject("guard"),windowId);
            if (finalPass) {
                if (guard==null || !picked.equals(guard)) { throw new ControlFailure("row_target_changed"); }
            } else { guard=copy(picked); }
            AccessibilityNodeInfo root=automation.getRootInActiveWindow();
            Rect rootBounds=new Rect(),rowBounds=new Rect(),targetBounds=new Rect(),anchorBounds=new Rect();
            try {
                if (root==null) { throw new ControlFailure("foreground_window_changed"); }
                validateNode(root,expected.getJSONObject("row_root"),windowId);
                root.getBoundsInScreen(rootBounds);row.getBoundsInScreen(rowBounds);
                picked.getBoundsInScreen(targetBounds);anchor.getBoundsInScreen(anchorBounds);
                if (rowBounds.isEmpty() || !rootBounds.contains(rowBounds) || !rowBounds.contains(targetBounds)
                        || !rowBounds.contains(anchorBounds)) { throw new ControlFailure("row_scope_changed"); }
            } finally { if(root!=null) { recycle(root); } }
            AccessibilityWindowInfo window=picked.getWindow();
            try {
                Rect bounds=new Rect();
                if (window==null || window.getId()!=windowId || window.getDisplayId()!=0
                        || window.getType()!=AccessibilityWindowInfo.TYPE_APPLICATION || !window.isActive() || !window.isFocused()) {
                    throw new ControlFailure("row_window_changed");
                }
                window.getBoundsInScreen(bounds);
                if (!bounds.contains(rootBounds)) { throw new ControlFailure("row_window_changed"); }
                displayId=window.getDisplayId();
            } finally { if(window!=null) { window.recycle(); } }
            if (finalPass) {
                if(rowCacheClearCount!=2) { throw new ControlFailure("cache_clear_failed"); }
                rowScopeValidated=true;
            }
        } finally { for(AccessibilityNodeInfo node:found) { recycle(node); } }
    }

    private void validatePositiveContext(UiAutomation automation, int windowId, String rootKey) throws Exception {
        String errorCode = positiveContextClick ? "positive_context_changed" : "area_context_changed";
        AccessibilityNodeInfo root = automation.getRootInActiveWindow();
        Rect rootBounds = new Rect();
        try {
            if (root == null) { throw new ControlFailure("foreground_window_changed"); }
            validateNode(root, expected.getJSONObject(rootKey), windowId);
            root.getBoundsInScreen(rootBounds);
            areaRootBounds = expected.getJSONObject(rootKey).getString("bounds");
            int nonTargetCount = 0;
            int blankCount = 0;
            int positiveCount = 0;
            for (int i = 0; i < context.length(); i++) {
                JSONObject item = context.getJSONObject(i);
                AccessibilityNodeInfo node = contextNodes[i];
                if (contextMatches[i] != 1 || node == null || (!positiveContextClick && node.equals(target))) {
                    throw new ControlFailure(errorCode);
                }
                if (!node.equals(target)) { nonTargetCount++; }
                validateNode(node, item.getJSONObject("description"), windowId);
                Rect bounds = new Rect();
                node.getBoundsInScreen(bounds);
                if (!matchesSelector(node, item.getJSONObject("selector")) || !rootBounds.contains(bounds)
                        || node.isCheckable() != item.getBoolean("checkable")
                        || node.isChecked() != item.getBoolean("checked")) {
                    throw new ControlFailure(errorCode);
                }
                if (checkedContextClick) {
                    if (string(node.getText()).isEmpty()) {
                        if (!CheckedContextPolicy.blank(string(node.getText()), string(node.getClassName()),
                                item.getJSONObject("selector").opt("checked") instanceof Boolean,
                                node.isVisibleToUser(), node.isEnabled(), node.isCheckable())) {
                            throw new ControlFailure(errorCode);
                        }
                        blankCount++;
                    } else {
                        if (string(node.getText()).trim().isEmpty()) { throw new ControlFailure(errorCode); }
                        positiveCount++;
                    }
                }
                for (int j = 0; j < i; j++) {
                    if (node.equals(contextNodes[j])) { throw new ControlFailure(errorCode); }
                }
            }
            if (positiveContextClick && nonTargetCount < 2) { throw new ControlFailure(errorCode); }
            if (checkedContextClick) {
                if (checkedContextCacheClearCount != 2
                        || !CheckedContextPolicy.complete(context.length(), blankCount, positiveCount, nonTargetCount)) {
                    throw new ControlFailure(errorCode);
                }
                checkedContextBlankCount = blankCount;
            }
        } finally { if (root != null) { recycle(root); } }
        AccessibilityWindowInfo window = target.getWindow();
        try {
            Rect bounds = new Rect();
            Rect windowBounds = new Rect();
            target.getBoundsInScreen(bounds);
            if (Build.VERSION.SDK_INT < 30 || window == null || window.getId() != windowId
                    || window.getDisplayId() != 0 || !window.isActive() || !window.isFocused()
                    || window.getType() != AccessibilityWindowInfo.TYPE_APPLICATION) {
                throw new ControlFailure("touch_window_not_supported");
            }
            window.getBoundsInScreen(windowBounds);
            touchX = bounds.centerX(); touchY = bounds.centerY();
            if (bounds.isEmpty() || !rootBounds.contains(bounds) || !windowBounds.contains(bounds)
                    || !bounds.contains(touchX, touchY)) { throw new ControlFailure("touch_geometry_changed"); }
            displayId = window.getDisplayId();
            contextValidated = true;
        } finally { if (window != null) { window.recycle(); } }
    }

    private void injectTap(UiAutomation automation, int offset) throws Exception {
        long downTime = SystemClock.uptimeMillis();
        try { injectEvent(automation, offset, MotionEvent.ACTION_DOWN, downTime); }
        finally {
            if (eventAttempts[offset] > 0) {
                injectEvent(automation, offset + 1, MotionEvent.ACTION_UP, downTime);
            }
        }
    }

    private void injectEvent(UiAutomation automation, int index, int eventAction, long downTime) throws Exception {
        eventUptimeMs[index] = SystemClock.uptimeMillis();
        if (index == 2) {
            interTapGapMs = eventUptimeMs[index] - eventUptimeMs[1];
            if (interTapGapMs < 60 || interTapGapMs > 120
                    || eventUptimeMs[index] - eventUptimeMs[0] > 160) {
                throw new ControlFailure("double_tap_gap_exceeded");
            }
        }
        MotionEvent event = MotionEvent.obtain(downTime, eventUptimeMs[index], eventAction, touchX, touchY, 0);
        event.setSource(InputDevice.SOURCE_TOUCHSCREEN);
        try {
            eventStartNs[index] = SystemClock.elapsedRealtimeNanos();
            eventAttempts[index]++;
            // Queue each event once; do not wait for application idle or handler completion.
            eventAccepted[index] = Boolean.toString(automation.injectInputEvent(event, false));
        } finally { eventEndNs[index] = SystemClock.elapsedRealtimeNanos(); event.recycle(); }
    }

    private void dispatchDoubleTap(UiAutomation automation) throws Exception {
        // The watchdog cannot finish between any DOWN and its finally-UP, or
        // schedule a delayed second tap after the instrumentation has ended.
        synchronized (dispatchLock) {
            checkDeadline();
            if (deadlineNs - SystemClock.elapsedRealtimeNanos() < TimeUnit.MILLISECONDS.toNanos(500)) {
                throw new ControlFailure("double_tap_budget_insufficient");
            }
            doubleTapTimeoutMs = ViewConfiguration.getDoubleTapTimeout();
            if (doubleTapTimeoutMs < 200) { throw new ControlFailure("double_tap_timing_not_supported"); }
            actionStartNs = SystemClock.elapsedRealtimeNanos();
            actionAttempted = true;
            try {
                injectTap(automation, 0);
                if (!eventAccepted[0].equals("true") || !eventAccepted[1].equals("true")) {
                    accepted = "false";
                    throw new ControlFailure("first_tap_not_accepted");
                }
                SystemClock.sleep(Math.max(0, eventUptimeMs[1] + 80 - SystemClock.uptimeMillis()));
                checkDeadline();
                interTapGapMs = SystemClock.uptimeMillis() - eventUptimeMs[1];
                if (interTapGapMs < 60 || interTapGapMs > 120
                        || SystemClock.uptimeMillis() - eventUptimeMs[0] > 160) {
                    throw new ControlFailure("double_tap_gap_exceeded");
                }
                injectTap(automation, 2);
                accepted = Boolean.toString(eventAccepted[2].equals("true") && eventAccepted[3].equals("true"));
            } finally { actionEndNs = SystemClock.elapsedRealtimeNanos(); }
            checkDeadline();
        }
    }

    private void validateNode(AccessibilityNodeInfo node, JSONObject description, int windowId) throws Exception {
        checkDeadline();
        if (!node.refresh() || node.getWindowId() != windowId || !matches(node, description)
                || !node.isEnabled() || !node.isVisibleToUser() || node.isPassword()) {
            throw new ControlFailure("target_changed");
        }
        Rect bounds = new Rect();
        node.getBoundsInScreen(bounds);
        if (bounds.left < 0 || bounds.top < 0 || bounds.isEmpty()) {
            throw new ControlFailure("target_not_actionable");
        }
    }

    private void findAnchor(AccessibilityNodeInfo node, int depth) throws Exception {
        visit(depth);
        if (matches(node, path.getJSONObject(0)) && matchesSelector(node) && ++matches == 1) {
            anchor = copy(node);
        }
        for (int i = 0; i < context.length(); i++) {
            JSONObject item = context.getJSONObject(i);
            if (matches(node, item.getJSONObject("description")) && matchesSelector(node, item.getJSONObject("selector"))
                    && ++contextMatches[i] == 1) { contextNodes[i] = copy(node); }
        }
        int children = node.getChildCount();
        for (int index = 0; index < children; index++) {
            AccessibilityNodeInfo child = node.getChild(index);
            if (child == null) { throw new ControlFailure("hierarchy_changed"); }
            try { findAnchor(child, depth + 1); } finally { recycle(child); }
        }
        if (children != node.getChildCount()) { throw new ControlFailure("hierarchy_changed"); }
    }

    private void collectCheckable(AccessibilityNodeInfo node, int depth, List<AccessibilityNodeInfo> result)
            throws Exception {
        visit(depth);
        if (node.isCheckable()) { result.add(copy(node)); }
        int children = node.getChildCount();
        for (int index = 0; index < children; index++) {
            AccessibilityNodeInfo child = node.getChild(index);
            if (child == null) { throw new ControlFailure("hierarchy_changed"); }
            try { collectCheckable(child, depth + 1, result); } finally { recycle(child); }
        }
        if (children != node.getChildCount()) { throw new ControlFailure("hierarchy_changed"); }
    }

    private void visit(int depth) throws ControlFailure {
        checkDeadline();
        if (++nodeCount > 5000 || depth > 128) { throw new ControlFailure("hierarchy_limit_exceeded"); }
    }

    private boolean matchesSelector(AccessibilityNodeInfo node) throws Exception {
        return matchesSelector(node, selector);
    }

    private static boolean matchesSelector(AccessibilityNodeInfo node, JSONObject selector) throws Exception {
        java.util.Iterator<String> keys = selector.keys();
        while (keys.hasNext()) {
            String key = keys.next();
            Object actual;
            switch (key) {
                case "text": actual = string(node.getText()); break;
                case "resource_id": actual = string(node.getViewIdResourceName()); break;
                case "content_desc": actual = string(node.getContentDescription()); break;
                case "package": actual = string(node.getPackageName()); break;
                case "class_name": actual = string(node.getClassName()); break;
                case "enabled": actual = node.isEnabled(); break;
                case "clickable": actual = node.isClickable(); break;
                case "checked": actual = node.isChecked(); break;
                case "selected": actual = node.isSelected(); break;
                case "visible": actual = node.isVisibleToUser(); break;
                default: throw new ControlFailure("invalid_arguments");
            }
            if (!selector.get(key).equals(actual)) { return false; }
        }
        return true;
    }

    private static void validateSelector(JSONObject selector) throws Exception {
        if (selector.length() < 1 || selector.length() > 10) { throw new IllegalArgumentException(); }
        java.util.Iterator<String> keys = selector.keys();
        while (keys.hasNext()) {
            String key = keys.next();
            boolean booleanKey = key.equals("enabled") || key.equals("clickable") || key.equals("checked")
                    || key.equals("selected") || key.equals("visible");
            boolean stringKey = key.equals("text") || key.equals("resource_id") || key.equals("content_desc")
                    || key.equals("package") || key.equals("class_name");
            if ((!booleanKey && !stringKey) || (booleanKey && !(selector.get(key) instanceof Boolean))
                    || (stringKey && (!(selector.get(key) instanceof String)
                    || selector.getString(key).length() > 8192))) { throw new IllegalArgumentException(); }
        }
    }

    private void validateChoiceContext(int windowId) throws Exception {
        AccessibilityNodeInfo parent = anchor.getParent();
        List<AccessibilityNodeInfo> choices = new ArrayList<>();
        try {
            if (parent == null || !string(parent.getClassName()).equals("android.widget.ListView")) {
                throw new ControlFailure("choice_parent_changed");
            }
            validateNode(parent, expected.getJSONObject("choice_parent"), windowId);
            collectCheckable(parent, 0, choices);
            int expectedChoices = 0;
            int checkedChoices = 0;
            boolean title = false;
            for (int i = 0; i < context.length(); i++) {
                JSONObject item = context.getJSONObject(i);
                AccessibilityNodeInfo node = contextNodes[i];
                if (contextMatches[i] != 1 || node == null) { throw new ControlFailure("choice_context_changed"); }
                validateNode(node, item.getJSONObject("description"), windowId);
                if (!matchesSelector(node, item.getJSONObject("selector"))
                        || node.isCheckable() != item.getBoolean("checkable")
                        || node.isChecked() != item.getBoolean("checked")) {
                    throw new ControlFailure("choice_context_changed");
                }
                if (node.isCheckable()) {
                    expectedChoices++;
                    int found = 0;
                    for (AccessibilityNodeInfo choice : choices) {
                        if (matches(choice, item.getJSONObject("description"))) { found++; }
                    }
                    if (found != 1) { throw new ControlFailure("choice_parent_changed"); }
                } else if (!string(node.getText()).isEmpty()) { title = true; }
            }
            for (AccessibilityNodeInfo choice : choices) {
                if (!choice.isEnabled() || !choice.isVisibleToUser() || choice.isPassword()) {
                    throw new ControlFailure("choice_context_changed");
                }
                if (choice.isChecked()) { checkedChoices++; }
            }
            if (!title || choices.size() < 2 || choices.size() > 16 || choices.size() != expectedChoices || checkedChoices != 1) {
                throw new ControlFailure("choice_context_changed");
            }
        } finally {
            for (AccessibilityNodeInfo choice : choices) { recycle(choice); }
            if (parent != null) { recycle(parent); }
        }
        AccessibilityWindowInfo window = target.getWindow();
        try {
            if (Build.VERSION.SDK_INT < 30 || window == null || window.getId() != windowId
                    || window.getDisplayId() != 0 || !window.isActive() || !window.isFocused()
                    || window.getType() != AccessibilityWindowInfo.TYPE_APPLICATION) {
                throw new ControlFailure("touch_window_not_supported");
            }
            Rect targetBounds = new Rect();
            Rect windowBounds = new Rect();
            target.getBoundsInScreen(targetBounds);
            window.getBoundsInScreen(windowBounds);
            touchX = targetBounds.centerX();
            touchY = targetBounds.centerY();
            if (targetBounds.isEmpty() || !windowBounds.contains(targetBounds)
                    || !targetBounds.contains(touchX, touchY) || !windowBounds.contains(touchX, touchY)) {
                throw new ControlFailure("touch_geometry_changed");
            }
            displayId = window.getDisplayId();
            contextValidated = true;
            choiceCount = 0;
            for (int i = 0; i < context.length(); i++) {
                if (context.getJSONObject(i).getBoolean("checkable")) { choiceCount++; }
            }
        } finally {
            if (window != null) { window.recycle(); }
        }
    }

    private static boolean matches(AccessibilityNodeInfo node, JSONObject expected) throws Exception {
        JSONObject actual = describe(node);
        for (String key : KEYS) {
            if (!expected.getString(key).equals(actual.getString(key))) { return false; }
        }
        return true;
    }

    private static void validateDescription(JSONObject item, String pkg) throws Exception {
        if (item.length() != KEYS.length) { throw new IllegalArgumentException(); }
        for (String key : KEYS) {
            if (!(item.get(key) instanceof String) || item.getString(key).length() > 8192) {
                throw new IllegalArgumentException();
            }
        }
        if (!item.getString("package").equals(pkg)) { throw new IllegalArgumentException(); }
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
        if (completed.get() || SystemClock.elapsedRealtimeNanos() >= deadlineNs) { throw new ControlFailure("deadline_exceeded"); }
    }

    private void report(String error) {
        synchronized (dispatchLock) {
            if (!completed.compareAndSet(false, true)) { return; }
        }
        Bundle result = new Bundle();
        result.putString("request", request);
        result.putString("control_protocol", "4");
        result.putString("control_version", "1.15");
        result.putString("control_action", action);
        result.putString("action_id", Integer.toString(actionId));
        result.putString("target_role", targetRole);
        if (showOnScreen) {
            result.putString("show_scope_validated", Boolean.toString(showScopeValidated));
            result.putString("show_cache_clear_count", Integer.toString(showCacheClearCount));
            result.putString("show_scroll_steps", Integer.toString(path == null ? -1 : path.length()-1));
            result.putString("show_root_bounds", showRootBounds);
            result.putString("display_id", Integer.toString(displayId));
        }
        if (positiveContextClick) {
            result.putString("context_mode", checkedContextClick ? "checked_context" : "positive_context");
            result.putString("context_validated", Boolean.toString(contextValidated));
            result.putString("context_count", Integer.toString(context == null ? 0 : context.length()));
            result.putString("context_root_bounds", areaRootBounds);
            result.putString("display_id", Integer.toString(displayId));
            if (checkedContextClick) {
                result.putString("checked_context_blank_count", Integer.toString(checkedContextBlankCount));
                result.putString("checked_context_cache_clear_count", Integer.toString(checkedContextCacheClearCount));
            }
        }
        if (action.equals("validated_area_double_tap")) {
            result.putString("context_validated", Boolean.toString(contextValidated));
            result.putString("context_count", Integer.toString(context == null ? 0 : context.length()));
            result.putString("area_root_bounds", areaRootBounds);
            result.putString("tap_count_requested", "2");
            result.putString("inter_tap_gap_ms", Long.toString(interTapGapMs));
            result.putString("double_tap_timeout_ms", Integer.toString(doubleTapTimeoutMs));
            result.putString("display_id", Integer.toString(displayId));
            result.putString("touch_x", Integer.toString(touchX));
            result.putString("touch_y", Integer.toString(touchY));
            String[] names = {"tap1_down", "tap1_up", "tap2_down", "tap2_up"};
            for (int i = 0; i < names.length; i++) {
                result.putString(names[i] + "_attempts", Integer.toString(eventAttempts[i]));
                result.putString(names[i] + "_accepted", eventAccepted[i]);
                result.putString(names[i] + "_start_ns", Long.toString(eventStartNs[i]));
                result.putString(names[i] + "_end_ns", Long.toString(eventEndNs[i]));
                result.putString(names[i] + "_uptime_ms", Long.toString(eventUptimeMs[i]));
            }
        }
        if (action.equals("validated_touch")) {
            result.putString("context_validated", Boolean.toString(contextValidated));
            result.putString("context_count", Integer.toString(context == null ? 0 : context.length()));
            result.putString("choice_count", Integer.toString(choiceCount));
            result.putString("down_attempts", Integer.toString(downAttempts));
            result.putString("up_attempts", Integer.toString(upAttempts));
            result.putString("down_accepted", downAccepted);
            result.putString("up_accepted", upAccepted);
            result.putString("down_start_ns", Long.toString(downStartNs));
            result.putString("down_end_ns", Long.toString(downEndNs));
            result.putString("up_start_ns", Long.toString(upStartNs));
            result.putString("up_end_ns", Long.toString(upEndNs));
            result.putString("down_uptime_ms", Long.toString(downUptimeMs));
            result.putString("up_uptime_ms", Long.toString(upUptimeMs));
            result.putString("touch_x", Integer.toString(touchX));
            result.putString("touch_y", Integer.toString(touchY));
            result.putString("display_id", Integer.toString(displayId));
        }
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
        result.putString("target_checkable", targetCheckable);
        result.putString("target_checked", targetChecked);
        result.putString("target_scrollable", targetScrollable);
        result.putString("target_actions", targetActions);
        if (action.equals("set_text")) {
            result.putString("target_editable", targetEditable);
            result.putString("target_password", targetPassword);
            result.putString("set_text_cache_clear_count", Integer.toString(setTextCacheClearCount));
            if (expected != null && expected.opt("replacement_text") instanceof String) {
                result.putString("requested_text_base64", Base64.encodeToString(expected.optString("replacement_text").getBytes(StandardCharsets.US_ASCII), Base64.NO_WRAP));
            }
        }
        if(rowScoped) {
            result.putString("row_scope_validated",Boolean.toString(rowScopeValidated));
            result.putString("row_checkable_count",Integer.toString(rowCheckableCount));
            result.putString("row_cache_clear_count",Integer.toString(rowCacheClearCount));
            result.putString("display_id",Integer.toString(displayId));
        }
        result.putString("guard_checked", guardChecked);
        if (error != null) { result.putString("control_error", error); }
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

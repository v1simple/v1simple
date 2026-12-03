package org.v1simple.observer;

/** Admission predicates for the layout-only action; no click or value authority. */
final class ShowOnScreenPolicy {
    static boolean schema(java.util.Set<String> keys) {
        return keys.equals(new java.util.HashSet<String>(java.util.Arrays.asList(
                "selector", "path", "target_steps", "clickable_ancestor", "expected_checked",
                "guard_steps", "guard", "checkable_target", "value", "range", "context",
                "choice_parent", "show_scroll_selector", "show_root")));
    }

    static boolean target(int sdk, String cls, boolean enabled, boolean checkable,
            boolean checked, boolean expectedChecked, boolean password, boolean advertised) {
        return sdk >= 34 && (cls.equals("android.widget.CheckBox") || cls.equals("android.widget.RadioButton"))
                && enabled && checkable && checked == expectedChecked && !password && advertised;
    }

    static boolean logical(boolean refreshed, boolean sameWindow, boolean sameDescription,
            boolean enabled, boolean password) {
        return refreshed && sameWindow && sameDescription && enabled && !password;
    }

    static boolean window(int sdk, boolean sameWindow, int display, boolean active,
            boolean focused, boolean application, boolean containsRootAndScroller) {
        return sdk >= 34 && sameWindow && display == 0 && active && focused
                && application && containsRootAndScroller;
    }
}

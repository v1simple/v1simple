package org.v1simple.observer;

/** The opt-in blank-caption rule, shared by request and refreshed-node checks. */
final class CheckedContextPolicy {
    private CheckedContextPolicy() {}

    static boolean blank(String text, String className, boolean checkedTyped,
            boolean visible, boolean enabled, boolean checkable) {
        return "".equals(text) && "android.widget.CheckBox".equals(className)
                && checkedTyped && visible && enabled && checkable;
    }

    static boolean complete(int count, int blanks, int positives, int nonTargets) {
        return count == 5 && blanks == 1 && positives == 4 && nonTargets == 5;
    }
}

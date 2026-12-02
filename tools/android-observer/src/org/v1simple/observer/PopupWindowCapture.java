package org.v1simple.observer;

import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.UiAutomation;
import android.graphics.Rect;
import android.os.Build;
import android.os.SystemClock;
import android.util.SparseArray;
import android.util.Xml;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityWindowInfo;
import java.io.StringWriter;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.TreeSet;
import org.json.JSONArray;
import org.json.JSONObject;
import org.xmlpull.v1.XmlSerializer;

/** Narrow nonfocused three-node popup observation, never an input operation. */
final class PopupWindowCapture implements AutoCloseable {
    final JSONObject binding = new JSONObject();
    final JSONArray inventory = new JSONArray();
    final JSONObject selection;
    final long deadline;
    final List<AccessibilityWindowInfo> windows = new ArrayList<>();
    AccessibilityNodeInfo anchor, popup, target;
    AccessibilityWindowInfo anchorWindow, popupWindow;
    String anchorXml, popupXml;
    int nodes;
    long readStartNs, readEndNs;

    static final class Failure extends Exception {
        private static final long serialVersionUID = 1L;
        final String code;
        Failure(String code) { this.code = code; }
    }

    static void configure(UiAutomation automation) throws Exception {
        if (automation == null || Build.VERSION.SDK_INT < 34) { throw new Failure("automation_unavailable"); }
        AccessibilityServiceInfo info = automation.getServiceInfo();
        if (info == null) { throw new Failure("service_info_unavailable"); }
        int flags = AccessibilityServiceInfo.FLAG_REPORT_VIEW_IDS
                | AccessibilityServiceInfo.FLAG_INCLUDE_NOT_IMPORTANT_VIEWS
                | AccessibilityServiceInfo.FLAG_RETRIEVE_INTERACTIVE_WINDOWS;
        info.flags |= flags;
        automation.setServiceInfo(info);
        info = automation.getServiceInfo();
        if (info == null || (info.flags & flags) != flags) { throw new Failure("window_flags_unavailable"); }
    }

    static JSONObject validateSelection(JSONObject request) throws Exception {
        if (request.length() != 2) { throw new Failure("invalid_selection"); }
        JSONObject selector = request.getJSONObject("selector");
        validateSelector(selector);
        String pkg = selector.getString("package");
        if (!pkg.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+")
                || !selector.getString("resource_id").equals(pkg+":id/rl")) { throw new Failure("invalid_selection"); }
        JSONArray context = request.getJSONArray("context");
        if (context.length() < 4 || context.length() > 12) { throw new Failure("invalid_selection"); }
        TreeSet<String> ids = new TreeSet<>();
        for (int i=0;i<context.length();i++) {
            JSONObject item=context.getJSONObject(i);
            validateSelector(item);
            if (!pkg.equals(item.getString("package")) || !item.getBoolean("visible")
                    || item.getString("text").isEmpty() || !ids.add(item.getString("resource_id"))) {
                throw new Failure("invalid_selection");
            }
        }
        for (String name:new String[]{"tvJBV1info","tvV1C","tvPriorityFrequency","tvPriorityBand"}) {
            if (!ids.contains(pkg+":id/"+name)) { throw new Failure("invalid_selection"); }
        }
        return request;
    }

    private PopupWindowCapture(JSONObject selection,long deadline) { this.selection=selection;this.deadline=deadline; }

    static PopupWindowCapture read(UiAutomation automation,JSONObject selection,long deadline) throws Exception {
        PopupWindowCapture result=new PopupWindowCapture(selection,deadline);
        try { result.capture(automation);return result; }
        catch (Exception error) { result.close();throw error; }
    }

    private void capture(UiAutomation automation) throws Exception {
        readStartNs=SystemClock.elapsedRealtimeNanos();check();
        if (!automation.clearCache()) { throw new Failure("cache_clear_failed"); }
        // One API inventory per attempt. Do not merge windows from earlier reads.
        SparseArray<List<AccessibilityWindowInfo>> displays=automation.getWindowsOnAllDisplays();
        if(displays==null){throw new Failure("windows_unavailable");}
        for(int i=0;i<displays.size();i++) {
            List<AccessibilityWindowInfo> returned=displays.valueAt(i);
            if(returned!=null){windows.addAll(returned);}
        }
        if(windows.size()>64){throw new Failure("window_limit");}
        List<AccessibilityWindowInfo> list=displays.get(0);
        if(list==null||list.isEmpty()){throw new Failure("windows_unavailable");}
        String pkg=selection.getJSONObject("selector").getString("package");
        int anchorCount=0,popupCount=0,focused=0;
        for (AccessibilityWindowInfo window:list) {
            check();
            if (window==null) { throw new Failure("window_unavailable"); }
                if (window.getDisplayId()!=0) { throw new Failure("window_display_changed"); }
            AccessibilityNodeInfo root=window.getRoot();
            if (root==null) { throw new Failure("root_unavailable"); }
            JSONObject metadata=window(window,root);
            inventory.put(metadata);
            if (window.isFocused()) { focused++; }
            if (window.isActive() && window.isFocused() && window.getType()==AccessibilityWindowInfo.TYPE_APPLICATION
                    && pkg.equals(string(root.getPackageName()))) {
                anchorCount++;
                if (anchor==null) { anchor=root;anchorWindow=window;root=null; }
            } else if (!window.isActive() && !window.isFocused() && window.getType()==AccessibilityWindowInfo.TYPE_APPLICATION
                    && pkg.equals(string(root.getPackageName())) && shape(root,window)) {
                popupCount++;
                if (popup==null) { popup=root;popupWindow=window;root=null; }
            }
            if (root!=null) { recycle(root); }
        }
        if (anchorCount!=1 || focused!=1) { throw new Failure("anchor_unavailable_or_ambiguous"); }
        if (popupCount!=1) { throw new Failure("popup_unavailable_or_ambiguous"); }
        if (popupWindow.getLayer()<=anchorWindow.getLayer()) { throw new Failure("popup_layer_changed"); }
        target=popup.getChild(0);
        if (target==null || !matches(target,selection.getJSONObject("selector"))) { throw new Failure("popup_target_changed"); }
        JSONArray context=selection.getJSONArray("context");
        JSONArray actualContext=new JSONArray();
        anchorXml=xml(anchor,anchorWindow.getId(),"focused_window");
        for (int i=0;i<context.length();i++) {
            List<AccessibilityNodeInfo> found=new ArrayList<>();
            try {
                find(anchor,context.getJSONObject(i),found,0);
                if (found.size()!=1 || !valid(found.get(0),anchorWindow.getId())) { throw new Failure("anchor_context_changed"); }
                actualContext.put(new JSONObject().put("selector",context.getJSONObject(i)).put("attributes",describe(found.get(0))));
            } finally { for (AccessibilityNodeInfo node:found) { recycle(node); } }
        }
        popupXml=xml(popup,popupWindow.getId(),"selected_popup_window");
        binding.put("anchor_window",window(anchorWindow,anchor));
        binding.put("popup_window",window(popupWindow,popup));
        binding.put("anchor_context",actualContext);
        JSONArray shape=new JSONArray();
        shape.put(describe(popup));shape.put(describe(target));
        AccessibilityNodeInfo image=target.getChild(0);
        try { if (image==null) { throw new Failure("popup_shape_changed"); }shape.put(describe(image)); }
        finally { if (image!=null) { recycle(image); } }
        binding.put("popup_nodes",shape);
        revalidate();
        readEndNs=SystemClock.elapsedRealtimeNanos();check();
    }

    void revalidate() throws Exception {
        check();
        if (!anchor.refresh() || anchor.getWindowId()!=anchorWindow.getId()
                || !popup.refresh() || !target.refresh() || !shape(popup,popupWindow)
                || !matches(target,selection.getJSONObject("selector"))) { throw new Failure("popup_or_anchor_changed"); }
        JSONArray context=selection.getJSONArray("context");
        for (int i=0;i<context.length();i++) {
            List<AccessibilityNodeInfo> found=new ArrayList<>();
            try {
                find(anchor,context.getJSONObject(i),found,0);
                if (found.size()!=1 || !valid(found.get(0),anchorWindow.getId())
                        || !equal(describe(found.get(0)),binding.getJSONArray("anchor_context").getJSONObject(i).getJSONObject("attributes"))) {
                    throw new Failure("anchor_context_changed");
                }
            } finally { for (AccessibilityNodeInfo node:found) { recycle(node); } }
        }
        AccessibilityWindowInfo current=anchor.getWindow();
        try { if (current==null || !equal(window(current,anchor),binding.getJSONObject("anchor_window"))) {
            throw new Failure("focused_window_changed");
        } } finally { if (current!=null) { current.recycle(); } }
        current=target.getWindow();
        try { if (current==null || !equal(window(current,popup),binding.getJSONObject("popup_window"))) {
            throw new Failure("popup_window_changed");
        } } finally { if (current!=null) { current.recycle(); } }
    }

    private boolean shape(AccessibilityNodeInfo root,AccessibilityWindowInfo window) throws Exception {
        if (!valid(root,window.getId()) || !string(root.getClassName()).equals("android.widget.FrameLayout")
                || root.getChildCount()!=1 || !string(root.getViewIdResourceName()).isEmpty()) { return false; }
        AccessibilityNodeInfo middle=root.getChild(0),image=null;
        try {
            if (middle==null || !valid(middle,window.getId()) || middle.getChildCount()!=1
                    || !string(middle.getClassName()).equals("android.widget.RelativeLayout")
                    || !matches(middle,selection.getJSONObject("selector"))) { return false; }
            image=middle.getChild(0);
            if (image==null || !valid(image,window.getId()) || image.getChildCount()!=0
                    || !string(image.getClassName()).equals("android.widget.ImageView")
                    || !string(image.getViewIdResourceName()).isEmpty()) { return false; }
            Rect bounds=new Rect();window.getBoundsInScreen(bounds);
            String pkg=selection.getJSONObject("selector").getString("package");
            for (AccessibilityNodeInfo node:new AccessibilityNodeInfo[]{root,middle,image}) {
                Rect actual=new Rect();node.getBoundsInScreen(actual);
                if (!bounds.equals(actual) || !pkg.equals(string(node.getPackageName())) || node.isCheckable()
                        || node.isClickable() || node.isLongClickable()) { return false; }
            }
            return true;
        } finally { if (image!=null) { recycle(image); }if (middle!=null) { recycle(middle); } }
    }

    private boolean valid(AccessibilityNodeInfo node,int windowId) throws Failure {
        check();Rect bounds=new Rect();node.getBoundsInScreen(bounds);
        return node.getWindowId()==windowId && node.isEnabled() && node.isVisibleToUser() && !node.isPassword()
                && bounds.left>=0 && bounds.top>=0 && !bounds.isEmpty();
    }

    private void find(AccessibilityNodeInfo node,JSONObject selector,List<AccessibilityNodeInfo> found,int depth) throws Exception {
        visit(depth);
        if (matches(node,selector)) { found.add(copy(node)); }
        int count=node.getChildCount();
        for(int i=0;i<count;i++) {
            AccessibilityNodeInfo child=node.getChild(i);
            if(child==null) { throw new Failure("hierarchy_changed"); }
            try { find(child,selector,found,depth+1); }finally { recycle(child); }
        }
        if(count!=node.getChildCount()) { throw new Failure("hierarchy_changed"); }
    }

    private String xml(AccessibilityNodeInfo root,int windowId,String scope) throws Exception {
        StringWriter writer=new BoundedWriter();XmlSerializer xml=Xml.newSerializer();xml.setOutput(writer);
        xml.startDocument("UTF-8",true);xml.startTag(null,"hierarchy");xml.attribute(null,"scope",scope);
        append(xml,root,windowId,0);xml.endTag(null,"hierarchy");xml.endDocument();
        String result=writer.toString();
        if(result.length()>196608) { throw new Failure("xml_limit"); }return result;
    }

    private void append(XmlSerializer xml,AccessibilityNodeInfo node,int windowId,int depth) throws Exception {
        visit(depth);
        if(node.getWindowId()!=windowId) { throw new Failure("hierarchy_window_changed"); }
        xml.startTag(null,"node");JSONObject attrs=describe(node);Iterator<String> keys=attrs.keys();
        while(keys.hasNext()) { String key=keys.next();xml.attribute(null,key,attrs.getString(key)); }
        int count=node.getChildCount();
        for(int i=0;i<count;i++) { AccessibilityNodeInfo child=node.getChild(i);
            if(child==null) { throw new Failure("hierarchy_changed"); }
            try { append(xml,child,windowId,depth+1); }finally { recycle(child); }
        }
        if(count!=node.getChildCount()) { throw new Failure("hierarchy_changed"); }xml.endTag(null,"node");
    }

    private static final class BoundedWriter extends StringWriter {
        @Override public void write(String value) {
            if(getBuffer().length()+value.length()>196608){throw new IllegalStateException("xml_limit");}super.write(value);
        }
        @Override public void write(int value) {
            if(getBuffer().length()+1>196608){throw new IllegalStateException("xml_limit");}super.write(value);
        }
        @Override public void write(char[] value,int offset,int length) {
            if(getBuffer().length()+length>196608){throw new IllegalStateException("xml_limit");}super.write(value,offset,length);
        }
    }

    private void visit(int depth) throws Failure { check();if(++nodes>12000 || depth>128) { throw new Failure("hierarchy_limit"); } }
    private void check() throws Failure { if(SystemClock.elapsedRealtimeNanos()>=deadline) { throw new Failure("deadline_exceeded"); } }

    static JSONObject describe(AccessibilityNodeInfo node) throws Exception {
        JSONObject result=new JSONObject();
        result.put("package",string(node.getPackageName()));result.put("resource-id",string(node.getViewIdResourceName()));
        result.put("class",string(node.getClassName()));result.put("text",node.isPassword()?"":string(node.getText()));
        result.put("content-desc",node.isPassword()?"":string(node.getContentDescription()));
        result.put("enabled",Boolean.toString(node.isEnabled()));result.put("visible-to-user",Boolean.toString(node.isVisibleToUser()));
        result.put("password",Boolean.toString(node.isPassword()));result.put("clickable",Boolean.toString(node.isClickable()));
        result.put("long-clickable",Boolean.toString(node.isLongClickable()));result.put("checkable",Boolean.toString(node.isCheckable()));
        result.put("checked",Boolean.toString(node.isChecked()));result.put("selected",Boolean.toString(node.isSelected()));
        Rect b=new Rect();node.getBoundsInScreen(b);result.put("bounds",bounds(b));result.put("window-id",Integer.toString(node.getWindowId()));
        TreeSet<Integer> actions=new TreeSet<>();for(AccessibilityNodeInfo.AccessibilityAction action:node.getActionList()) { actions.add(action.getId()); }
        StringBuilder ids=new StringBuilder();for(int id:actions) { if(ids.length()>0){ids.append(',');}ids.append(id); }result.put("actions",ids.toString());
        Iterator<String> keys=result.keys();while(keys.hasNext()) { if(result.getString(keys.next()).length()>8192) { throw new Failure("text_limit"); } }
        return result;
    }

    private static JSONObject window(AccessibilityWindowInfo window,AccessibilityNodeInfo root) throws Exception {
        Rect b=new Rect();window.getBoundsInScreen(b);
        return new JSONObject().put("id",window.getId()).put("type",window.getType()).put("display_id",window.getDisplayId())
                .put("layer",window.getLayer()).put("active",window.isActive()).put("focused",window.isFocused())
                .put("bounds",bounds(b)).put("root_package",string(root.getPackageName()));
    }
    static String bounds(Rect b) { return "["+b.left+","+b.top+"]["+b.right+","+b.bottom+"]"; }
    private static String string(CharSequence value) { return value==null?"":value.toString(); }
    @SuppressWarnings("deprecation") private static AccessibilityNodeInfo copy(AccessibilityNodeInfo node) { return AccessibilityNodeInfo.obtain(node); }
    @SuppressWarnings("deprecation") private static void recycle(AccessibilityNodeInfo node) { node.recycle(); }
    @Override public void close() {
        if(target!=null){recycle(target);}if(popup!=null){recycle(popup);}if(anchor!=null){recycle(anchor);}
        for(AccessibilityWindowInfo window:windows){window.recycle();}
    }
    /** Window IDs are retained locally; reconnecting UiAutomation can renumber them. */
    static boolean sameWindowRoles(JSONObject left,JSONObject right) throws Exception {
        return equal(roleBinding(left),roleBinding(right));
    }

    private static JSONObject roleBinding(JSONObject source) throws Exception {
        if(source.length()!=4 || !source.has("anchor_window") || !source.has("popup_window")
                || !source.has("anchor_context") || !source.has("popup_nodes")) {
            throw new Failure("window_binding_mismatch");
        }
        JSONObject result=new JSONObject(source.toString());
        JSONObject anchor=result.getJSONObject("anchor_window"),popup=result.getJSONObject("popup_window");
        if(!(anchor.get("id") instanceof Integer)||!(popup.get("id") instanceof Integer)) {
            throw new Failure("window_binding_mismatch");
        }
        int anchorId=anchor.getInt("id"),popupId=popup.getInt("id");
        if(anchorId<0||popupId<0||anchorId==popupId){throw new Failure("window_binding_mismatch");}
        JSONArray context=result.getJSONArray("anchor_context"),nodes=result.getJSONArray("popup_nodes");
        if(context.length()<4||context.length()>12||nodes.length()!=3){throw new Failure("window_binding_mismatch");}
        for(int i=0;i<context.length();i++) {
            JSONObject attrs=context.getJSONObject(i).getJSONObject("attributes");
            if(!attrs.getString("window-id").equals(Integer.toString(anchorId))){throw new Failure("window_binding_mismatch");}
            attrs.remove("window-id");
        }
        for(int i=0;i<nodes.length();i++) {
            JSONObject attrs=nodes.getJSONObject(i);
            if(!attrs.getString("window-id").equals(Integer.toString(popupId))){throw new Failure("window_binding_mismatch");}
            attrs.remove("window-id");
        }
        // Exclude only these role-consistent, session-local ID fields. Every
        // selector, attribute, geometry, focus/layer/package and context remains.
        anchor.remove("id");popup.remove("id");return result;
    }

    static boolean equal(Object left,Object right) throws Exception {
        if(left instanceof JSONObject && right instanceof JSONObject) {
            JSONObject a=(JSONObject)left,b=(JSONObject)right;if(a.length()!=b.length()){return false;}
            Iterator<String> keys=a.keys();while(keys.hasNext()){String k=keys.next();if(!b.has(k)||!equal(a.get(k),b.get(k))){return false;}}return true;
        }
        if(left instanceof JSONArray && right instanceof JSONArray) {
            JSONArray a=(JSONArray)left,b=(JSONArray)right;if(a.length()!=b.length()){return false;}
            for(int i=0;i<a.length();i++){if(!equal(a.get(i),b.get(i))){return false;}}return true;
        }
        return left==null?right==null:left.equals(right);
    }
    static void validateSelector(JSONObject selector) throws Exception {
        if(selector.length()<1||selector.length()>10){throw new Failure("invalid_selection");}
        Iterator<String> keys=selector.keys();while(keys.hasNext()) {
            String k=keys.next();boolean bool=k.equals("enabled")||k.equals("clickable")||k.equals("checked")||k.equals("selected")||k.equals("visible");
            boolean text=k.equals("text")||k.equals("package")||k.equals("resource_id")||k.equals("content_desc")||k.equals("class_name");
            if((!bool&&!text)||(bool&&!(selector.get(k) instanceof Boolean))||(text&&(!(selector.get(k) instanceof String)||selector.getString(k).length()>8192))){throw new Failure("invalid_selection");}
        }
    }
    static boolean matches(AccessibilityNodeInfo node,JSONObject selector) throws Exception {
        JSONObject attrs=describe(node);Iterator<String> keys=selector.keys();while(keys.hasNext()) {
            String k=keys.next();String attr=k.equals("resource_id")?"resource-id":k.equals("content_desc")?"content-desc":k.equals("class_name")?"class":k.equals("visible")?"visible-to-user":k;
            Object wanted=selector.get(k);if(!attrs.getString(attr).equals(wanted instanceof Boolean?Boolean.toString((Boolean)wanted):(String)wanted)){return false;}
        }return true;
    }
}

package org.v1simple.observer;

import android.app.Instrumentation;
import android.app.UiAutomation;
import android.graphics.Rect;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Base64;
import android.view.InputDevice;
import android.view.MotionEvent;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** Explicit one-touch operation for the independently observed three-node popup. */
public final class PopupControl extends Instrumentation {
    private final AtomicBoolean completed=new AtomicBoolean();
    private final Object dispatch=new Object();
    private String request="",accepted="unknown",downAccepted="unknown",upAccepted="unknown";
    private JSONObject selection,expected,binding;
    private String inventory="";
    private int timeoutMs,attempts,downAttempts,upAttempts,x,y;
    private long started,deadline,before,actionStart,actionEnd,downStart,downEnd,upStart,upEnd,downUptime,upUptime;
    private boolean actionAttempted;
    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        try {
            request=args.getString("request","");timeoutMs=Integer.parseInt(args.getString("timeout_ms","0"));
            String encoded=args.getString("selection_base64",""),observed=args.getString("expected_popup_base64","");
            if(!request.matches("[a-f0-9]{32}")||!args.getString("popup_control_protocol","").equals("1")
                    ||timeoutMs<100||timeoutMs>10000||encoded.length()>65536||observed.length()>65536){throw new IllegalArgumentException();}
            selection=PopupWindowCapture.validateSelection(new JSONObject(new String(Base64.decode(encoded,Base64.NO_WRAP),StandardCharsets.UTF_8)));
            expected=new JSONObject(new String(Base64.decode(observed,Base64.NO_WRAP),StandardCharsets.UTF_8));
        }catch(Exception error){report("invalid_arguments");return;}start();
    }
    @Override public void onStart() {
        started=SystemClock.elapsedRealtimeNanos();deadline=started+TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        ScheduledExecutorService watchdog=Executors.newSingleThreadScheduledExecutor();
        watchdog.schedule(()->report("deadline_exceeded"),timeoutMs,TimeUnit.MILLISECONDS);
        try {
            UiAutomation automation=getUiAutomation(UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            PopupWindowCapture.configure(automation);
            PopupWindowCapture capture=null;
            while(!completed.get()&&SystemClock.elapsedRealtimeNanos()<deadline) {
                attempts++;
                try {capture=PopupWindowCapture.read(automation,selection,deadline);break;}
                catch(PopupWindowCapture.Failure error){if(!PopupObserver.availability(error.code)){throw error;}SystemClock.sleep(16);}
            }
            if(capture==null){throw new PopupWindowCapture.Failure("deadline_exceeded");}
            try(PopupWindowCapture current=capture) {
                binding=current.binding;inventory=current.inventory.toString();
                if(!PopupWindowCapture.sameWindowRoles(binding,expected)){throw new PopupWindowCapture.Failure("popup_or_context_changed");}
                current.revalidate();
                Rect target=new Rect(),window=new Rect(),anchor=new Rect();
                current.target.getBoundsInScreen(target);current.popupWindow.getBoundsInScreen(window);current.anchorWindow.getBoundsInScreen(anchor);
                x=target.centerX();y=target.centerY();
                if(!target.contains(x,y)||!window.contains(target)||!anchor.contains(window)){
                    throw new PopupWindowCapture.Failure("popup_geometry_changed");
                }
                before=SystemClock.elapsedRealtimeNanos();
                synchronized(dispatch) {
                    if(completed.get()||SystemClock.elapsedRealtimeNanos()>=deadline){throw new PopupWindowCapture.Failure("deadline_exceeded");}
                    actionStart=SystemClock.elapsedRealtimeNanos();actionAttempted=true;downUptime=SystemClock.uptimeMillis();
                    MotionEvent down=MotionEvent.obtain(downUptime,downUptime,MotionEvent.ACTION_DOWN,x,y,0);down.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                    try {downStart=SystemClock.elapsedRealtimeNanos();downAttempts++;downAccepted=Boolean.toString(automation.injectInputEvent(down,true));}
                    finally {
                        downEnd=SystemClock.elapsedRealtimeNanos();down.recycle();upUptime=SystemClock.uptimeMillis();
                        MotionEvent up=MotionEvent.obtain(downUptime,upUptime,MotionEvent.ACTION_UP,x,y,0);up.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                        try {upStart=SystemClock.elapsedRealtimeNanos();upAttempts++;upAccepted=Boolean.toString(automation.injectInputEvent(up,true));}
                        finally {upEnd=SystemClock.elapsedRealtimeNanos();up.recycle();actionEnd=SystemClock.elapsedRealtimeNanos();}
                    }
                    accepted=Boolean.toString(downAccepted.equals("true")&&upAccepted.equals("true"));
                    if(SystemClock.elapsedRealtimeNanos()>=deadline){throw new PopupWindowCapture.Failure("deadline_exceeded");}
                }
            }
            report(null);
        }catch(PopupWindowCapture.Failure error){report(error.code);}
        catch(Exception error){report(actionAttempted?"input_outcome_uncertain":"popup_control_failed");}
        finally{watchdog.shutdownNow();}
    }
    private void report(String error) {
        synchronized(dispatch){if(!completed.compareAndSet(false,true)){return;}}
        Bundle out=new Bundle();out.putString("request",request);out.putString("popup_control_protocol","1");out.putString("popup_version","1.15");
        out.putString("control_action","validated_window_touch");out.putString("target_role","popup");
        out.putString("window_identity_scope","per_instrumentation_role_consistent");
        try {
            if(expected!=null) {
                out.putString("source_anchor_window_id",Integer.toString(expected.getJSONObject("anchor_window").getInt("id")));
                out.putString("source_popup_window_id",Integer.toString(expected.getJSONObject("popup_window").getInt("id")));
            }
            if(binding!=null) {
                out.putString("action_anchor_window_id",Integer.toString(binding.getJSONObject("anchor_window").getInt("id")));
                out.putString("action_popup_window_id",Integer.toString(binding.getJSONObject("popup_window").getInt("id")));
            }
        }catch(Exception ignored) { /* An error receipt still retains the original raw request. */ }
        out.putString("device_start_ns",Long.toString(started));out.putString("before_ns",Long.toString(before));
        out.putString("action_start_ns",Long.toString(actionStart));out.putString("action_end_ns",Long.toString(actionEnd));
        out.putString("device_end_ns",Long.toString(SystemClock.elapsedRealtimeNanos()));out.putString("action_attempted",Boolean.toString(actionAttempted));
        out.putString("accepted",accepted);out.putString("down_attempts",Integer.toString(downAttempts));out.putString("up_attempts",Integer.toString(upAttempts));
        out.putString("down_accepted",downAccepted);out.putString("up_accepted",upAccepted);out.putString("down_start_ns",Long.toString(downStart));
        out.putString("down_end_ns",Long.toString(downEnd));out.putString("up_start_ns",Long.toString(upStart));out.putString("up_end_ns",Long.toString(upEnd));
        out.putString("down_uptime_ms",Long.toString(downUptime));out.putString("up_uptime_ms",Long.toString(upUptime));
        out.putString("touch_x",Integer.toString(x));out.putString("touch_y",Integer.toString(y));out.putString("display_id","0");
        out.putString("attempts",Integer.toString(attempts));
        if(binding!=null){out.putString("popup_binding_base64",PopupObserver.encode(binding.toString()));out.putString("popup_inventory_base64",PopupObserver.encode(inventory));}
        if(error!=null){out.putString("control_error",error);}finish(error==null?-1:0,out);
    }
}

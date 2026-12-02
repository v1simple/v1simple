package org.v1simple.observer;

import android.app.Instrumentation;
import android.app.UiAutomation;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Base64;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** Read-only selected popup and independent focused-window context. */
public final class PopupObserver extends Instrumentation {
    private final AtomicBoolean completed=new AtomicBoolean();
    private String request="";
    private JSONObject selection;
    private int timeoutMs, attempts;
    private long started,deadline;
    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        try {
            request=args.getString("request","");timeoutMs=Integer.parseInt(args.getString("timeout_ms","0"));
            String encoded=args.getString("selection_base64","");
            if(!request.matches("[a-f0-9]{32}")||timeoutMs<100||timeoutMs>10000||encoded.length()>65536){throw new IllegalArgumentException();}
            selection=PopupWindowCapture.validateSelection(new JSONObject(new String(Base64.decode(encoded,Base64.NO_WRAP),StandardCharsets.UTF_8)));
        }catch(Exception error){report("invalid_arguments",null);return;}start();
    }
    @Override public void onStart() {
        started=SystemClock.elapsedRealtimeNanos();deadline=started+TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        ScheduledExecutorService watchdog=Executors.newSingleThreadScheduledExecutor();
        watchdog.schedule(()->report("deadline_exceeded",null),timeoutMs,TimeUnit.MILLISECONDS);
        try {
            UiAutomation automation=getUiAutomation(UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            PopupWindowCapture.configure(automation);
            while(!completed.get()&&SystemClock.elapsedRealtimeNanos()<deadline) {
                attempts++;
                try(PopupWindowCapture capture=PopupWindowCapture.read(automation,selection,deadline)) {
                    report(null,capture);return;
                }catch(PopupWindowCapture.Failure error) {
                    if(!availability(error.code)){throw error;}SystemClock.sleep(16);
                }
            }
            report("deadline_exceeded",null);
        }catch(PopupWindowCapture.Failure error){report(error.code,null);}
        catch(Exception error){report("popup_observation_failed",null);}
        finally{watchdog.shutdownNow();}
    }
    static boolean availability(String code) {
        return code.equals("windows_unavailable")||code.equals("root_unavailable")
                ||code.equals("anchor_unavailable_or_ambiguous")||code.equals("popup_unavailable_or_ambiguous");
    }
    private void report(String error,PopupWindowCapture capture) {
        if(!completed.compareAndSet(false,true)){return;}
        Bundle out=new Bundle();out.putString("request",request);out.putString("popup_observer_protocol","1");
        out.putString("popup_version","1.11");out.putString("input_sent","false");out.putString("attempts",Integer.toString(attempts));
        out.putString("device_start_ns",Long.toString(started));out.putString("device_end_ns",Long.toString(SystemClock.elapsedRealtimeNanos()));
        if(error!=null){out.putString("popup_error",error);}
        else{
            out.putString("anchor_xml_base64",encode(capture.anchorXml));out.putString("popup_xml_base64",encode(capture.popupXml));
            out.putString("popup_binding_base64",encode(capture.binding.toString()));out.putString("popup_inventory_base64",encode(capture.inventory.toString()));
            out.putString("read_start_ns",Long.toString(capture.readStartNs));out.putString("read_end_ns",Long.toString(capture.readEndNs));
        }
        finish(error==null?-1:0,out);
    }
    static String encode(String value){return Base64.encodeToString(value.getBytes(StandardCharsets.UTF_8),Base64.NO_WRAP);}
}

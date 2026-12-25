/*
 * WineDesktop class
 *
 * Copyright 2013-2017 Alexandre Julliard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

package org.winehq.wine;

import android.annotation.TargetApi;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.input.InputManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.preference.PreferenceManager;
import android.system.ErrnoException;
import android.text.InputType;
import android.util.Log;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CountDownLatch;

import static android.system.Os.setenv;
import static android.system.Os.getenv;

/* Wine and the views its windows are, in any process and window: an activity's (WineActivity), or
 * another program's that shows them. Used on the main thread, but where it says otherwise. */
public abstract class WineDesktop extends ContextWrapper
{
    private native void wine_init();
    public native void wine_desktop_changed( int width, int height );
    public native void wine_config_changed( int dpi );
    public native void wine_surface_changed( int hwnd, Surface surface, boolean client );
    public native boolean wine_motion_event( int hwnd, int action, int x, int y, int state, int vscroll );
    public native boolean wine_keyboard_event( int hwnd, int action, int keycode, int state );

    private final String LOGTAG = "wine";

    protected TopView top_view;
    protected WineWindow desktop_window;
    private boolean shows_picture;
    protected WineWindow message_window;
    private PointerIcon current_cursor;
    private Pads pads;
    private final ScreenKeyboard screen_keyboard = new ScreenKeyboard();

    private static final Handler uiHandler = new Handler(Looper.getMainLooper());

    public WineDesktop( Context context )
    {
        super( context );
    }

    /* the desktop's view is there to be shown */
    protected abstract void show_view( View view );

    /* what the desktop has room for */
    protected abstract Rect window_bounds();

    /* whether a program's window shows a picture: it drew one, which can be long after the window opened */
    protected void picture_changed( boolean shows ) {}

    /* the program's mouse pointer */
    protected void pointer_changed( PointerIcon icon ) {}

    /* a touch met a text field, or something else; whether the app opens and closes a keyboard of its own for it */
    protected boolean text_field( boolean met ) { return false; }

    /* starts the first program; once in a process */
    public void start()
    {
        new Thread( new Runnable() { public void run() { loadWine(); }} ).start();
    }

    @TargetApi(21)
    @SuppressWarnings("deprecation")
    private String[] get_supported_abis()
    {
        if (Build.VERSION.SDK_INT >= 21) return Build.SUPPORTED_ABIS;
        return new String[]{ Build.CPU_ABI };
    }

    /* What an app that hosts Wine as part of itself decides; Wine's own package keeps these. */

    /* the folder that holds the ABI folders and share/wine */
    protected File engine_dir() { return getFilesDir(); }

    protected File prefix_dir() { return new File( getFilesDir(), "prefix" ); }

    /* the desktop's size, which is then scaled to the window; called on a thread of its own */
    protected String desktop_size( Rect window ) { return window.width() + "x" + window.height(); }

    /* the desktop's scale: 100% at a size of its own, which is then scaled to the window */
    protected int desktop_dpi() { return getResources().getConfiguration().densityDpi; }

    /* the first program, started with the environment set here once Wine's side of the activity is up */
    protected String[] start_command( String loader, String desktop )
    {
        boolean script = new File( prefix_dir(), "drive_c/winestart.cmd" ).exists();
        return new String[] { loader, "c:\\windows\\system32\\explorer.exe", "/desktop=" + desktop,
                              script ? "c:\\winestart.cmd" : "c:\\windows\\system32\\wineconsole.exe" };
    }

    /* where the first program's output goes when no log is asked for */
    protected File command_output() { return new File( "/dev/null" ); }

    /* the first program runs; called on a thread of its own, as command_ended is */
    protected void command_started( Process process ) {}

    protected void command_ended( int status ) {}

    /* Wine is starting, until the desktop is there */
    protected void show_progress( int max, String message ) {}
    protected void progress_made() {}
    protected void hide_progress() {}

    private String get_wine_abi()
    {
        for (String abi : get_supported_abis())
        {
            File server = new File( engine_dir(), abi + "/bin/wineserver" );
            if (server.canExecute()) return abi;
        }
        Log.e( LOGTAG, "could not find a supported ABI" );
        return null;
    }

    private String get_so_dir( String abi )
    {
        if (abi.equals( "x86" )) return "/i386-unix";
        if (abi.equals( "x86_64" )) return "/x86_64-unix";
        if (abi.equals( "armeabi-v7a" )) return "/arm-unix";
        if (abi.equals( "arm64-v8a" )) return "/aarch64-unix";
        return "";
    }

    private void putenv( String name, String val )
    {
        try
        {
            setenv( name, val, true );
        }
        catch ( Exception e )
        {
            e.printStackTrace();
        }
    }

    private void loadWine()
    {
        copyAssetFiles();

        String wine_abi = get_wine_abi();
        File libdir = new File( engine_dir(), wine_abi + "/lib" );
        File dlldir = new File( libdir, "wine" );
        File prefix = prefix_dir();
        File loader = new File( dlldir, get_so_dir(wine_abi) + "/wine" );
        File log = null;
        String locale = Locale.getDefault().getLanguage() + "_" +
            Locale.getDefault().getCountry() + ".UTF-8";

        putenv( "WINEPREFIX", prefix.toString() );
        putenv( "LD_LIBRARY_PATH", libdir.toString() + ":" + getPackageResourcePath() + "!/lib/" + wine_abi + ":" + getApplicationInfo().nativeLibraryDir );
        putenv( "LC_ALL", locale );
        // Without Mono or Gecko in the build, a new prefix would stop on their install dialogs.
        File share = new File( engine_dir(), "share/wine" );
        String missing = (new File( share, "mono" ).exists() ? "" : "mscoree,") +
                         (new File( share, "gecko" ).exists() ? "" : "mshtml,");
        if (!missing.isEmpty()) putenv( "WINEDLLOVERRIDES", missing.substring( 0, missing.length() - 1 ) + "=" );
        putenv( "LANG", locale );

        String winedebug = readFileString( new File( prefix, "winedebug" ));
        if (winedebug == null) winedebug = readFileString( new File( getFilesDir(), "winedebug" ));
        if (winedebug != null)
        {
            log = new File( getFilesDir(), "log" );
            putenv( "WINEDEBUG", winedebug );
            putenv( "WINEDEBUGLOG", log.toString() );
            Log.i( LOGTAG, "logging to " + log.toString() );
            log.delete();
        }

        show_progress( 0, "Setting up the Windows environment..." );

        for ( String lib : new String[] { "ntdll.so", "win32u.so", "wineandroid.so" } )
            System.load( dlldir.toString() + get_so_dir(wine_abi) + "/" + lib );
        prefix.mkdirs();
        pads = new Pads( new File( prefix, ".android-pads" ));

        runWine( loader.toString(), log );
    }

    private final void runWine( String loader, File log )
    {
        CountDownLatch latch = new CountDownLatch(1);
        // The desktop fills the window; an empty size would give explorer's 800x600 default.
        String desktop = "shell," + desktop_size( window_bounds() ) + ",android";
        String[] cmd = start_command( loader, desktop );

        postToUiThread( new Runnable() { public void run() {
            try { wine_init(); } finally { latch.countDown(); }
        }});
        try { latch.await(); } catch ( Exception e ) {}

        int status = -1;
        try {
            Process process = new ProcessBuilder(cmd)
                .redirectErrorStream(true)
                .redirectOutput(ProcessBuilder.Redirect.appendTo(
                    log != null ? log : command_output()
                ))
                .start();
            command_started( process );
            status = process.waitFor();
        } catch (IOException | InterruptedException e) {
            Log.e( LOGTAG, "Failed to run " + String.join(" ", cmd) + ": " + e);
        }
        command_ended( status );
    }

    private final boolean isFileWanted( String name )
    {
        if (name.equals( "files.sum" )) return true;
        if (name.startsWith( "share/" )) return true;
        for (String abi : get_supported_abis())
        {
            if (name.startsWith( abi + "/system/" )) return false;
            if (name.startsWith( abi + "/" )) return true;
        }
        if (name.startsWith( "x86/" )) return true;
        return false;
    }

    private final boolean isFileExecutable( String name )
    {
        return !name.equals( "files.sum" ) && !name.startsWith( "share/" );
    }

    private final HashMap<String,String> readMapFromInputStream( InputStream in )
    {
        HashMap<String,String> map = new HashMap<String,String>();
        String str;

        try
        {
            BufferedReader reader = new BufferedReader( new InputStreamReader( in, "UTF-8" ));
            while ((str = reader.readLine()) != null)
            {
                String entry[] = str.split( "\\s+", 2 );
                if (entry.length == 2 && isFileWanted( entry[1] )) map.put( entry[1], entry[0] );
            }
        }
        catch( IOException e ) { }
        return map;
    }

    private final HashMap<String,String> readMapFromDiskFile( String file )
    {
        try
        {
            return readMapFromInputStream( new FileInputStream( new File( getFilesDir(), file )));
        }
        catch( IOException e ) { return new HashMap<String,String>(); }
    }

    private final HashMap<String,String> readMapFromAssetFile( String file )
    {
        try
        {
            return readMapFromInputStream( getAssets().open( file ) );
        }
        catch( IOException e ) { return new HashMap<String,String>(); }
    }

    private final String readFileString( File file )
    {
        try
        {
            FileInputStream in = new FileInputStream( file );
            BufferedReader reader = new BufferedReader( new InputStreamReader( in, "UTF-8" ));
            return reader.readLine();
        }
        catch( IOException e ) { return null; }
    }

    private final void copyAssetFile( String src )
    {
        File dest = new File( getFilesDir(), src );
        try
        {
            Log.i( LOGTAG, "extracting " + dest );
            dest.getParentFile().mkdirs();
            dest.delete();
            if (dest.createNewFile())
            {
                InputStream in = getAssets().open( src );
                FileOutputStream out = new FileOutputStream( dest );
                int read;
                byte[] buffer = new byte[65536];

                while ((read = in.read( buffer )) > 0) out.write( buffer, 0, read );
                out.close();
                if (isFileExecutable( src )) dest.setExecutable( true, true );
            }
            else
                Log.i( LOGTAG, "Failed to create file "  + dest );
        }
        catch( IOException e )
        {
            Log.i( LOGTAG, "Failed to copy asset file to " + dest );
            dest.delete();
        }
    }

    private final void deleteAssetFile( String src )
    {
        File dest = new File( getFilesDir(), src );
        Log.i( LOGTAG, "deleting " + dest );
        dest.delete();
    }

    private final void copyAssetFiles()
    {
        String new_sum = readMapFromAssetFile( "sums.sum" ).get( "files.sum" );
        if (new_sum == null) return;  // no assets

        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences( this );
        String old_sum = prefs.getString( "files.sum", "" );
        if (old_sum.equals( new_sum )) return;  // no change
        prefs.edit().putString( "files.sum", new_sum ).apply();

        HashMap<String,String> existing_files = readMapFromDiskFile( "files.sum" );
        HashMap<String,String> new_files = readMapFromAssetFile( "files.sum" );
        ArrayList<String> copy_files = new ArrayList<String>();
        copy_files.add( "files.sum" );

        for (Map.Entry<String, String> entry : new_files.entrySet())
        {
            String name = entry.getKey();
            if (!entry.getValue().equals( existing_files.remove( name ))) copy_files.add( name );
        }

        show_progress( copy_files.size(), "Extracting files..." );

        for (String name : existing_files.keySet()) deleteAssetFile( name );

        for (String name : copy_files)
        {
            copyAssetFile( name );
            progress_made();
        }
    }

    /* The window that shows the desktop asks these before its views; whether a controller's event was taken. */

    public boolean pad_event( KeyEvent event ) { return pads != null && pads.key_event( event ); }

    public boolean pad_event( MotionEvent event ) { return pads != null && pads.motion_event( event ); }

    public void touched( MotionEvent event ) { screen_keyboard.touched( event ); }

    /* Input that another window got, in the desktop view's coordinates. */

    public void send_input( InputEvent event )
    {
        if (event instanceof KeyEvent)
        {
            KeyEvent key = (KeyEvent)event;
            if (!pad_event( key ) && top_view != null) top_view.dispatchKeyEvent( key );
        }
        else if (event.isFromSource( InputDevice.SOURCE_CLASS_POINTER ) &&
                 ((MotionEvent)event).getActionMasked() <= MotionEvent.ACTION_POINTER_UP)
        {
            touched( (MotionEvent)event );
            if (top_view != null) top_view.dispatchTouchEvent( (MotionEvent)event );
        }
        else if (!pad_event( (MotionEvent)event ) && top_view != null)
            top_view.dispatchGenericMotionEvent( (MotionEvent)event );
    }

    /* input goes elsewhere: nothing stays held */
    public void release_input()
    {
        if (pads != null) pads.release_all();
    }

    public void close()
    {
        if (pads != null) pads.close();
    }

    /* for programs that show no text cursor over their text fields */
    public void show_screen_keyboard() { screen_keyboard.show(); }

    // The system's keyboard. A touch opens it where the program shows the text cursor, the one sign of a text
    // field that programs drawing their own controls give as well

    private class ScreenKeyboard implements View.OnApplyWindowInsetsListener
    {
        private static final long CURSOR_MILLIS = 500;

        private boolean text_cursor;
        private boolean wanted;    // while false Android finds no text field, and keys take no way through the keyboard
        private boolean by_touch;
        private boolean visible;
        private long touch_time = -CURSOR_MILLIS;
        private int covered;  // the bottom of the screen that is the keyboard's

        public void touched( MotionEvent event )
        {
            if (!event.isFromSource( InputDevice.SOURCE_TOUCHSCREEN )) return;
            if (event.getActionMasked() != MotionEvent.ACTION_UP || top_view == null) return;
            touch_time = SystemClock.uptimeMillis();
            follow_cursor();
        }

        /* it reaches Android after the touch that moved it */
        public void cursor_changed( int id )
        {
            text_cursor = id == PointerIcon.TYPE_TEXT;
            if (SystemClock.uptimeMillis() - touch_time < CURSOR_MILLIS) follow_cursor();
        }

        private void follow_cursor()
        {
            if (text_field( text_cursor )) return;
            if (text_cursor)
            {
                if (wanted && visible) return;
                show();
                by_touch = true;
            }
            else if (by_touch) hide();
        }

        public void show()
        {
            View view = text_view();
            if (view == null) return;
            wanted = true;
            by_touch = false;
            view.requestFocus();
            manager().restartInput( view );
            manager().showSoftInput( view, 0 );
        }

        private void hide()
        {
            View view = text_view();
            if (view != null) manager().hideSoftInputFromWindow( view.getWindowToken(), 0 );
            closed();
        }

        private void closed()
        {
            wanted = by_touch = false;
            if (text_view() != null) manager().restartInput( text_view() );
        }

        private View text_view()
        {
            View focused = top_view == null ? null : top_view.findFocus();
            if (focused instanceof WineView) return focused;
            return desktop_window == null ? null : desktop_window.window_group.get_content_view();
        }

        private InputMethodManager manager() { return getSystemService( InputMethodManager.class ); }

        public InputConnection connect( WineView view, EditorInfo info )
        {
            if (!wanted) return null;
            info.inputType = InputType.TYPE_NULL;  // no words held back for suggestions: the program wants keys
            info.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;
            return new BaseInputConnection( view, false )
            {
                @Override
                public boolean deleteSurroundingText( int before, int after )
                {
                    for (int i = 0; i < before; i++) press( KeyEvent.KEYCODE_DEL );
                    for (int i = 0; i < after; i++) press( KeyEvent.KEYCODE_FORWARD_DEL );
                    return true;
                }

                private void press( int key )
                {
                    sendKeyEvent( new KeyEvent( KeyEvent.ACTION_DOWN, key ));
                    sendKeyEvent( new KeyEvent( KeyEvent.ACTION_UP, key ));
                }
            };
        }

        /* the desktop is fitted to the room the keyboard leaves */
        @Override
        public WindowInsets onApplyWindowInsets( View view, WindowInsets insets )
        {
            boolean was_visible = visible;
            visible = insets.isVisible( WindowInsets.Type.ime() );
            int height = visible ? insets.getInsets( WindowInsets.Type.ime() ).bottom : 0;
            if (height != covered)
            {
                covered = height;
                top_view.fit_desktop();
            }
            if (was_visible && !visible) closed();
            return insets;
        }
    }

    // The controllers Android tells this process of, passed on to Wine's controller bus: it connects to a socket
    // in the prefix, gets each controller's whole state and sends rumble back (winebus.sys/bus_android.c)

    private class Pads implements InputManager.InputDeviceListener, Runnable
    {
        private static final int ADDED = 1, REMOVED = 2, STATE = 3, RUMBLE = 4;
        private static final int MESSAGE_SIZE = 24, AXES = 6;
        private static final int DPAD_UP = 10, DPAD_RIGHT = 11, DPAD_DOWN = 12, DPAD_LEFT = 13;

        private class Pad
        {
            int keys;     // held buttons, as bits by their number in the bus's report
            int hat;      // the D-pad's when it is an axis
            final short[] axes = new short[AXES];
        }

        private final InputManager manager = getSystemService( InputManager.class );
        private final HashMap<Integer,Pad> pads = new HashMap<Integer,Pad>();
        private final LocalSocket bound = new LocalSocket();
        private LocalServerSocket server;
        private LocalSocket bus;

        Pads( File socket )
        {
            socket.delete();
            try
            {
                bound.bind( new LocalSocketAddress( socket.toString(), LocalSocketAddress.Namespace.FILESYSTEM ));
                server = new LocalServerSocket( bound.getFileDescriptor() );
            }
            catch ( IOException e )
            {
                Log.e( LOGTAG, "no controllers: " + e );
                return;
            }
            manager.registerInputDeviceListener( this, uiHandler );
            for (int id : manager.getInputDeviceIds()) onInputDeviceAdded( id );
            new Thread( this, "wine-pads" ).start();
        }

        /* the bus, one at a time: it goes with the prefix's last program and comes with the next */
        @Override
        public void run()
        {
            while (true)
            {
                try
                {
                    LocalSocket socket = server.accept();
                    synchronized (this)
                    {
                        bus = socket;
                        for (Integer id : pads.keySet()) send( ADDED, id, 0, null );
                    }
                    read( socket.getInputStream() );
                    socket.close();
                }
                catch ( IOException e )
                {
                    if (server == null || !server.getFileDescriptor().valid()) return;
                }
            }
        }

        private void read( InputStream in ) throws IOException
        {
            byte[] bytes = new byte[MESSAGE_SIZE];
            int have = 0, got;
            while ((got = in.read( bytes, have, MESSAGE_SIZE - have )) > 0)
            {
                if ((have += got) < MESSAGE_SIZE) continue;
                have = 0;
                ByteBuffer message = ByteBuffer.wrap( bytes ).order( ByteOrder.LITTLE_ENDIAN );
                if (message.getInt() == RUMBLE)
                    rumble( message.getInt(), message.getInt(), message.getShort() & 0xffff, message.getShort() & 0xffff );
            }
        }

        private void rumble( int id, int duration, int strong, int weak )
        {
            InputDevice device = manager.getInputDevice( id );
            Vibrator motor = device == null ? null : device.getVibrator();
            int strength = Math.max( strong, weak ) >> 8;
            if (motor == null || !motor.hasVibrator()) return;
            if (strength == 0 || duration == 0) motor.cancel();
            else motor.vibrate( VibrationEffect.createOneShot( duration & 0xffffffffL, motor.hasAmplitudeControl()
                                                               ? strength : VibrationEffect.DEFAULT_AMPLITUDE ));
        }

        private synchronized void send( int type, int id, int buttons, short[] axes )
        {
            if (bus == null) return;
            ByteBuffer message = ByteBuffer.allocate( MESSAGE_SIZE ).order( ByteOrder.LITTLE_ENDIAN );
            message.putInt( type ).putInt( id ).putInt( buttons );
            for (int i = 0; axes != null && i < AXES; i++) message.putShort( axes[i] );
            try
            {
                bus.getOutputStream().write( message.array() );
            }
            catch ( IOException e )
            {
                bus = null;
            }
        }

        private void send_state( int id, Pad pad )
        {
            send( STATE, id, pad.keys | pad.hat, pad.axes );
        }

        @Override
        public synchronized void onInputDeviceAdded( int id )
        {
            InputDevice device = manager.getInputDevice( id );
            if (device == null || device.isVirtual() || pads.containsKey( id )) return;
            if (!device.supportsSource( InputDevice.SOURCE_GAMEPAD ) || !device.supportsSource( InputDevice.SOURCE_JOYSTICK )) return;
            pads.put( id, new Pad() );
            send( ADDED, id, 0, null );
        }

        @Override
        public synchronized void onInputDeviceRemoved( int id )
        {
            if (pads.remove( id ) != null) send( REMOVED, id, 0, null );
        }

        @Override
        public void onInputDeviceChanged( int id )
        {
        }

        /* another window took the input: nothing stays held */
        synchronized void release_all()
        {
            for (Map.Entry<Integer,Pad> entry : pads.entrySet())
            {
                entry.setValue( new Pad() );
                send_state( entry.getKey(), entry.getValue() );
            }
        }

        void close()
        {
            manager.unregisterInputDeviceListener( this );
            try { bound.close(); } catch ( IOException e ) {}
        }

        /* a button's number in the bus's report */
        private int button_of( int keycode )
        {
            switch (keycode)
            {
            case KeyEvent.KEYCODE_BUTTON_A: return 0;
            case KeyEvent.KEYCODE_BUTTON_B: return 1;
            case KeyEvent.KEYCODE_BUTTON_X: return 2;
            case KeyEvent.KEYCODE_BUTTON_Y: return 3;
            case KeyEvent.KEYCODE_BUTTON_L1: return 4;
            case KeyEvent.KEYCODE_BUTTON_R1: return 5;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return 6;
            case KeyEvent.KEYCODE_BUTTON_START: return 7;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return 8;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return 9;
            case KeyEvent.KEYCODE_DPAD_UP: return DPAD_UP;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return DPAD_RIGHT;
            case KeyEvent.KEYCODE_DPAD_DOWN: return DPAD_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return DPAD_LEFT;
            case KeyEvent.KEYCODE_BUTTON_MODE: return 16;
            default: return -1;
            }
        }

        synchronized boolean key_event( KeyEvent event )
        {
            Pad pad = pads.get( event.getDeviceId() );
            if (pad == null) return false;
            boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
            int keycode = event.getKeyCode(), button = button_of( keycode );
            if (button >= 0) pad.keys = down ? pad.keys | 1 << button : pad.keys & ~(1 << button);
            else if (keycode == KeyEvent.KEYCODE_BUTTON_L2 || keycode == KeyEvent.KEYCODE_BUTTON_R2)
            {
                boolean left = keycode == KeyEvent.KEYCODE_BUTTON_L2;
                if (has_trigger( event.getDevice(), left )) return true;  // its axis says more
                pad.axes[left ? 4 : 5] = down ? Short.MAX_VALUE : 0;
            }
            else return false;
            send_state( event.getDeviceId(), pad );
            return true;
        }

        private boolean has( InputDevice device, int axis )
        {
            return device != null && device.getMotionRange( axis, InputDevice.SOURCE_JOYSTICK ) != null;
        }

        private boolean has_trigger( InputDevice device, boolean left )
        {
            return has( device, left ? MotionEvent.AXIS_LTRIGGER : MotionEvent.AXIS_RTRIGGER ) ||
                   has( device, left ? MotionEvent.AXIS_BRAKE : MotionEvent.AXIS_GAS );
        }

        private short stick( float value )
        {
            return (short)Math.round( Math.max( -1, Math.min( 1, value )) * Short.MAX_VALUE );
        }

        private short trigger( MotionEvent event, int axis, int other )
        {
            return stick( Math.max( 0, Math.max( event.getAxisValue( axis ), event.getAxisValue( other ))));
        }

        synchronized boolean motion_event( MotionEvent event )
        {
            Pad pad = pads.get( event.getDeviceId() );
            if (pad == null || !event.isFromSource( InputDevice.SOURCE_JOYSTICK )) return false;
            /* the right stick is Z and RZ; the triggers have axes of their own beside it */
            float hat_x = event.getAxisValue( MotionEvent.AXIS_HAT_X ), hat_y = event.getAxisValue( MotionEvent.AXIS_HAT_Y );
            pad.axes[0] = stick( event.getAxisValue( MotionEvent.AXIS_X ));
            pad.axes[1] = stick( -event.getAxisValue( MotionEvent.AXIS_Y ));
            pad.axes[2] = stick( event.getAxisValue( MotionEvent.AXIS_Z ));
            pad.axes[3] = stick( -event.getAxisValue( MotionEvent.AXIS_RZ ));
            pad.axes[4] = trigger( event, MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_BRAKE );
            pad.axes[5] = trigger( event, MotionEvent.AXIS_RTRIGGER, MotionEvent.AXIS_GAS );
            pad.hat = (hat_y < -0.5f ? 1 << DPAD_UP : 0) | (hat_x > 0.5f ? 1 << DPAD_RIGHT : 0) |
                      (hat_y > 0.5f ? 1 << DPAD_DOWN : 0) | (hat_x < -0.5f ? 1 << DPAD_LEFT : 0);
            send_state( event.getDeviceId(), pad );
            return true;
        }
    }

    //
    // Generic Wine window class
    //

    private HashMap<Integer,WineWindow> win_map = new HashMap<Integer,WineWindow>();

    protected class WineWindow
    {
        static protected final int HWND_MESSAGE = 0xfffffffd;
        static protected final int SWP_NOZORDER = 0x04;
        static protected final int WS_VISIBLE = 0x10000000;
        static protected final int WS_MINIMIZE = 0x20000000;
        static private final int SHOWN_SIDE = 64;

        protected int hwnd;
        protected int owner;
        protected int style;
        protected boolean visible;
        protected boolean drawn;  // it or a window in it
        protected Rect visible_rect;
        protected Rect client_rect;
        protected WineWindow parent;
        protected ArrayList<WineWindow> children;
        protected Surface window_surface;
        protected SurfaceTexture window_surftex;
        protected WineWindowGroup window_group;
        protected WineWindowGroup client_group;

        public WineWindow( int w, WineWindow parent )
        {
            Log.i( LOGTAG, String.format( "create hwnd %08x", w ));
            hwnd = w;
            owner = 0;
            style = 0;
            visible = false;
            visible_rect = client_rect = new Rect( 0, 0, 0, 0 );
            this.parent = parent;
            children = new ArrayList<WineWindow>();
            win_map.put( w, this );
            if (parent != null) parent.children.add( this );
        }

        public void destroy()
        {
            Log.i( LOGTAG, String.format( "destroy hwnd %08x", hwnd ));
            visible = false;
            win_map.remove( hwnd );
            if (parent != null) parent.children.remove( this );
            destroy_window_groups();
            update_picture();
        }

        public WineWindowGroup create_window_groups()
        {
            if (client_group != null) return client_group;
            window_group = new WineWindowGroup( this );
            client_group = new WineWindowGroup( this );
            window_group.addView( client_group );
            client_group.set_layout( client_rect.left - visible_rect.left,
                                     client_rect.top - visible_rect.top,
                                     client_rect.right - visible_rect.left,
                                     client_rect.bottom - visible_rect.top );
            if (parent != null)
            {
                parent.create_window_groups();
                if (visible) add_view_to_parent();
                window_group.set_layout( visible_rect.left, visible_rect.top,
                                         visible_rect.right, visible_rect.bottom );
            }
            return client_group;
        }

        public void destroy_window_groups()
        {
            if (window_group != null)
            {
                if (parent != null && parent.client_group != null) remove_view_from_parent();
                window_group.destroy_view();
            }
            if (client_group != null) client_group.destroy_view();
            window_group = null;
            client_group = null;
        }

        public View create_whole_view()
        {
            if (window_group == null) create_window_groups();
            window_group.create_view( false ).layout( 0, 0, visible_rect.right - visible_rect.left, visible_rect.bottom - visible_rect.top );
            return window_group;
        }

        public void create_client_view()
        {
            if (client_group == null) create_window_groups();
            Log.i( LOGTAG, String.format( "creating client view %08x %s", hwnd, client_rect ));
            client_group.create_view( true ).layout( 0, 0, client_rect.right - client_rect.left, client_rect.bottom - client_rect.top );
        }

        protected void add_view_to_parent()
        {
            int pos = parent.client_group.getChildCount() - 1;

            // the content view is always last
            if (pos >= 0 && parent.client_group.getChildAt( pos ) == parent.client_group.get_content_view()) pos--;

            for (int i = 0; i < parent.children.size() && pos >= 0; i++)
            {
                WineWindow child = parent.children.get( i );
                if (child == this) break;
                if (!child.visible) continue;
                if (child == ((WineWindowGroup)parent.client_group.getChildAt( pos )).get_window()) pos--;
            }
            parent.client_group.addView( window_group, pos + 1 );
        }

        protected void remove_view_from_parent()
        {
            parent.client_group.removeView( window_group );
        }

        protected void set_zorder( WineWindow prev )
        {
            int pos = -1;

            parent.children.remove( this );
            if (prev != null) pos = parent.children.indexOf( prev );
            parent.children.add( pos + 1, this );
        }

        protected void sync_views_zorder()
        {
            int i, j;

            for (i = parent.children.size() - 1, j = 0; i >= 0; i--)
            {
                WineWindow child = parent.children.get( i );
                if (!child.visible) continue;
                View child_view = parent.client_group.getChildAt( j );
                if (child_view == parent.client_group.get_content_view()) continue;
                if (child != ((WineWindowGroup)child_view).get_window()) break;
                j++;
            }
            while (i >= 0)
            {
                WineWindow child = parent.children.get( i-- );
                if (child.visible) child.window_group.bringToFront();
            }
        }

        public void pos_changed( int flags, int insert_after, int owner, int style,
                                 Rect window_rect, Rect client_rect, Rect visible_rect )
        {
            boolean was_visible = visible;
            this.visible_rect = visible_rect;
            this.client_rect = client_rect;
            this.style = style;
            this.owner = owner;
            visible = (style & (WS_VISIBLE | WS_MINIMIZE)) == WS_VISIBLE;

            Log.i( LOGTAG, String.format( "pos changed hwnd %08x after %08x owner %08x style %08x win %s client %s visible %s flags %08x",
                                          hwnd, insert_after, owner, style, window_rect, client_rect, visible_rect, flags ));

            if ((flags & SWP_NOZORDER) == 0 && parent != null) set_zorder( get_window( insert_after ));

            if (window_group != null)
            {
                window_group.set_layout( visible_rect.left, visible_rect.top,
                                         visible_rect.right, visible_rect.bottom );
                if (parent != null)
                {
                    if (!was_visible && visible) add_view_to_parent();
                    else if (was_visible && !visible) remove_view_from_parent();
                    else if (visible && (flags & SWP_NOZORDER) == 0) sync_views_zorder();
                }
                else if (this == desktop_window) top_view.fit_desktop();
            }

            if (client_group != null)
                client_group.set_layout( client_rect.left - visible_rect.left,
                                         client_rect.top - visible_rect.top,
                                         client_rect.right - visible_rect.left,
                                         client_rect.bottom  - visible_rect.top );
            update_picture();
        }

        public void picture_drawn()
        {
            WineWindow top = this;
            while (top.parent != null && top.parent != desktop_window) top = top.parent;
            top.drawn = true;
            update_picture();
        }

        /* one a player sees; smaller ones are helpers that programs keep off the screen */
        protected boolean shows_picture()
        {
            return visible && drawn && parent == desktop_window &&
                   Math.min( visible_rect.width(), visible_rect.height() ) >= SHOWN_SIDE;
        }

        public void set_parent( WineWindow new_parent )
        {
            Log.i( LOGTAG, String.format( "set parent hwnd %08x parent %08x -> %08x",
                                          hwnd, parent.hwnd, new_parent.hwnd ));
            if (window_group != null)
            {
                if (visible) remove_view_from_parent();
                new_parent.create_window_groups();
                window_group.set_layout( visible_rect.left, visible_rect.top,
                                         visible_rect.right, visible_rect.bottom );
            }
            parent.children.remove( this );
            parent = new_parent;
            parent.children.add( this );
            if (visible && window_group != null) add_view_to_parent();
        }

        public int get_hwnd()
        {
            return hwnd;
        }

        public void update_window_surface()
        {
            Log.i( LOGTAG, String.format( "set window surface hwnd %08x %s", hwnd, window_surface ));
            if (window_surface != null) wine_surface_changed( hwnd, window_surface, false );
        }

        public void set_window_surface( SurfaceTexture surftex )
        {
            if (surftex == null) window_surface = null;
            else if (surftex != window_surftex)
            {
                window_surftex = surftex;
                window_surface = new Surface( surftex );
            }
            update_window_surface();
        }

        public void get_event_pos( MotionEvent event, int[] pos )
        {
            pos[0] = Math.round( event.getX() + window_group.getLeft() );
            pos[1] = Math.round( event.getY() + window_group.getTop() );
        }
    }

    //
    // Window group for a Wine window, optionally containing a content view
    //

    protected class WineWindowGroup extends ViewGroup
    {
        private View content_view;
        private WineWindow win;

        WineWindowGroup( WineWindow win )
        {
            super( WineDesktop.this );
            this.win = win;
            setVisibility( View.VISIBLE );
        }

        /* wrapper for layout() making sure that the view is not empty */
        public void set_layout( int left, int top, int right, int bottom )
        {
            if (right <= left + 1) right = left + 2;
            if (bottom <= top + 1) bottom = top + 2;
            layout( left, top, right, bottom );
        }

        @Override
        protected void onLayout( boolean changed, int left, int top, int right, int bottom )
        {
            if (content_view != null) content_view.layout( 0, 0, right - left, bottom - top );
        }

        public View create_view( boolean is_client )
        {
            if (content_view != null) return content_view;
            content_view = is_client ? new ClientView( WineDesktop.this, win ) : new WineView( WineDesktop.this, win );
            addView( content_view );
            return content_view;
        }

        public void destroy_view()
        {
            if (content_view == null) return;
            removeView( content_view );
            content_view = null;
        }

        public View get_content_view()
        {
            return content_view;
        }

        public WineWindow get_window()
        {
            return win;
        }
    }

    // Shows what a window draws through Vulkan or OpenGL: the driver puts its buffers on this view's surface,
    // which the system's compositor shows through a hole in the window

    protected class ClientView extends SurfaceView implements SurfaceHolder.Callback
    {
        private WineWindow window;

        public ClientView( Context c, WineWindow win )
        {
            super( c );
            window = win;
            getHolder().addCallback( this );
            setFocusable( false );
            setFocusableInTouchMode( false );
        }

        @Override
        public void surfaceCreated( SurfaceHolder holder )
        {
        }

        @Override
        public void surfaceChanged( SurfaceHolder holder, int format, int width, int height )
        {
            Log.i( LOGTAG, String.format( "client surface hwnd %08x %dx%d", window.hwnd, width, height ));
            wine_surface_changed( window.hwnd, holder.getSurface(), true );
        }

        @Override
        public void surfaceDestroyed( SurfaceHolder holder )
        {
            Log.i( LOGTAG, String.format( "client surface hwnd %08x gone", window.hwnd ));
            wine_surface_changed( window.hwnd, null, true );
        }
    }

    // View used for all Wine windows, backed by a TextureView

    protected class WineView extends TextureView implements TextureView.SurfaceTextureListener
    {
        private static final int PICTURE_SIDE = 256;
        private WineWindow window;

        public WineView( Context c, WineWindow win )
        {
            super( c );
            window = win;
            setSurfaceTextureListener( this );
            setVisibility( VISIBLE );
            setOpaque( false );
            setFocusable( true );
            setFocusableInTouchMode( true );
        }

        public WineWindow get_window()
        {
            return window;
        }

        @Override
        public boolean onCheckIsTextEditor()
        {
            return screen_keyboard.wanted;
        }

        @Override
        public InputConnection onCreateInputConnection( EditorInfo info )
        {
            return screen_keyboard.connect( this, info );
        }

        @Override
        public void onSurfaceTextureAvailable( SurfaceTexture surftex, int width, int height )
        {
            Log.i( LOGTAG, String.format( "onSurfaceTextureAvailable win %08x %dx%d", window.hwnd, width, height ));
            window.set_window_surface( surftex );
        }

        @Override
        public void onSurfaceTextureSizeChanged( SurfaceTexture surftex, int width, int height )
        {
            Log.i( LOGTAG, String.format( "onSurfaceTextureSizeChanged win %08x %dx%d", window.hwnd, width, height ));
            window.update_window_surface();
        }

        @Override
        public boolean onSurfaceTextureDestroyed( SurfaceTexture surftex )
        {
            Log.i( LOGTAG, String.format( "onSurfaceTextureDestroyed win %08x", window.hwnd ));
            window.set_window_surface( null );
            return false;  // hold on to the texture since the app may still be using it
        }

        @Override
        public void onSurfaceTextureUpdated(SurfaceTexture surftex)
        {
            if (!window.drawn && window != desktop_window && has_picture()) window.picture_drawn();
        }

        /* more than one colour inside its frame: a window is cleared long before its program draws in it */
        private boolean has_picture()
        {
            Bitmap picture = getBitmap( Math.min( getWidth(), PICTURE_SIDE ), Math.min( getHeight(), PICTURE_SIDE ));
            if (picture == null) return false;
            Rect inside = new Rect( window.client_rect );
            inside.offset( -window.visible_rect.left, -window.visible_rect.top );
            int left = inside.left * picture.getWidth() / getWidth() + 1;
            int top = inside.top * picture.getHeight() / getHeight() + 1;
            int width = Math.min( inside.right * picture.getWidth() / getWidth(), picture.getWidth() ) - 1 - left;
            int height = Math.min( inside.bottom * picture.getHeight() / getHeight(), picture.getHeight() ) - 1 - top;
            if (width <= 0 || height <= 0 || left < 0 || top < 0) return true;  // all frame
            int[] pixels = new int[width * height];
            picture.getPixels( pixels, 0, width, left, top, width, height );
            for (int pixel : pixels) if (pixel != pixels[0]) return true;
            return false;
        }

        @TargetApi(24)
        public PointerIcon onResolvePointerIcon( MotionEvent event, int index )
        {
            return current_cursor;
        }

        @Override
        public boolean onGenericMotionEvent( MotionEvent event )
        {
            if (window.parent != null && window.parent != desktop_window) return false;  // let the parent handle it

            if ((event.getSource() & InputDevice.SOURCE_CLASS_POINTER) != 0)
            {
                /* Primary button press/release is also reported through touch down/up
                 * on some Android devices. Sending both paths to Wine leaves it with
                 * duplicate mouse button events, which can desynchronize button state
                 * and break capture/activation after window moves.
                 */
                if ((event.getActionMasked() == MotionEvent.ACTION_BUTTON_PRESS ||
                     event.getActionMasked() == MotionEvent.ACTION_BUTTON_RELEASE) &&
                    event.getActionButton() == MotionEvent.BUTTON_PRIMARY)
                    return true;

                int[] pos = new int[2];
                window.get_event_pos( event, pos );
                Log.i( LOGTAG, String.format( "view motion event win %08x action %d pos %d,%d buttons %04x view %d,%d",
                                              window.hwnd, event.getAction(), pos[0], pos[1],
                                              event.getButtonState(), getLeft(), getTop() ));
                return wine_motion_event( window.hwnd, event.getAction(), pos[0], pos[1],
                                          event.getButtonState(), (int)event.getAxisValue(MotionEvent.AXIS_VSCROLL)  );
            }
            return super.onGenericMotionEvent(event);
        }

        @Override
        public boolean onTouchEvent( MotionEvent event )
        {
            if (window.parent != null && window.parent != desktop_window) return false;  // let the parent handle it

            int[] pos = new int[2];
            window.get_event_pos( event, pos );
            Log.i( LOGTAG, String.format( "view touch event win %08x action %d pos %d,%d buttons %04x view %d,%d",
                                          window.hwnd, event.getAction(), pos[0], pos[1],
                                          event.getButtonState(), getLeft(), getTop() ));
            return wine_motion_event( window.hwnd, event.getAction(), pos[0], pos[1],
                                      event.getButtonState(), 0 );
        }

        @Override
        public boolean dispatchKeyEvent( KeyEvent event )
        {
            Log.i( LOGTAG, String.format( "view key event win %08x action %d keycode %d (%s)",
                                          window.hwnd, event.getAction(), event.getKeyCode(),
                                          KeyEvent.keyCodeToString( event.getKeyCode() )));;
            if (event.getAction() == KeyEvent.ACTION_MULTIPLE && event.getCharacters() != null)
            {
                for (char c : event.getCharacters().toCharArray())
                    wine_keyboard_event( window.hwnd, KeyEvent.ACTION_MULTIPLE, c, event.getMetaState() );
                return true;
            }
            boolean ret = wine_keyboard_event( window.hwnd, event.getAction(), event.getKeyCode(),
                                               event.getMetaState() );
            if (!ret) ret = super.dispatchKeyEvent(event);
            return ret;
        }
    }

    // The top-level desktop view group

    protected class TopView extends ViewGroup
    {
        public TopView( Context context )
        {
            super( context );
            message_window = new WineWindow( WineWindow.HWND_MESSAGE, null );
            message_window.create_window_groups();
        }

        @Override
        protected void onSizeChanged( int width, int height, int old_width, int old_height )
        {
            Log.i( LOGTAG, String.format( "desktop size %dx%d", width, height ));
            wine_desktop_changed( width, height );
            fit_desktop();
        }

        // Fits a desktop resized by a mode change to the screen; Android maps input through the same transform
        public void fit_desktop()
        {
            if (desktop_window == null || desktop_window.window_group == null) return;
            int width = desktop_window.visible_rect.width();
            int height = desktop_window.visible_rect.height();
            int room = getHeight() - screen_keyboard.covered;
            if (width <= 0 || height <= 0 || getWidth() <= 0 || room <= 0) return;

            float scale = Math.min( (float)getWidth() / width, (float)room / height );
            View group = desktop_window.window_group;
            group.setPivotX( 0 );
            group.setPivotY( 0 );
            group.setScaleX( scale );
            group.setScaleY( scale );
            group.setTranslationX( (getWidth() - width * scale) / 2 );
            group.setTranslationY( (room - height * scale) / 2 );
            Log.i( LOGTAG, String.format( Locale.ROOT, "desktop %dx%d fit to %dx%d scale %.4f",
                                          width, height, getWidth(), room, scale ));
        }

        @Override
        protected void onLayout( boolean changed, int left, int top, int right, int bottom )
        {
            // nothing to do
        }
    }

    private void update_picture()
    {
        boolean shows = false;
        if (desktop_window != null)
            for (WineWindow child : desktop_window.children) shows |= child.shows_picture();
        if (shows == shows_picture) return;
        shows_picture = shows;
        picture_changed( shows );
    }

    protected WineWindow get_window( int hwnd )
    {
        return win_map.get( hwnd );
    }

    // Entry points for the device driver

    public void create_desktop_view()
    {
        Log.i( LOGTAG, "create desktop view ");
        top_view = new TopView( this );
        top_view.setOnApplyWindowInsetsListener( screen_keyboard );
        top_view.setBackgroundColor( Color.BLACK );  // around a desktop of another shape
        show_view( top_view );
        hide_progress();
        wine_config_changed( desktop_dpi() );
    }

    public void create_window( int hwnd, boolean is_desktop, int parent )
    {
        WineWindow win = get_window( hwnd );
        if (win == null)
        {
            win = new WineWindow( hwnd, is_desktop ? null : get_window( parent ) );
            win.create_window_groups();
            if (win.parent == desktop_window) win.create_whole_view();
            if (is_desktop)
            {
                desktop_window = win;
                top_view.addView( desktop_window.create_whole_view() );
                desktop_window.client_group.bringToFront();
                View desktop = desktop_window.window_group.get_content_view();
                desktop.setAlpha( 0 );  // there for input; the programs' windows lie on the background
                desktop.requestFocus();
            }
        }
    }

    public void create_client_view( int hwnd )
    {
        WineWindow win = get_window( hwnd );
        if (win != null) win.create_client_view();
    }

    public void destroy_window( int hwnd )
    {
        WineWindow win = get_window( hwnd );
        if (win != null) win.destroy();
    }

    public void set_window_parent( int hwnd, int parent )
    {
        WineWindow win = get_window( hwnd );
        if (win == null) return;
        win.set_parent( get_window( parent ) );
        if (win.parent == desktop_window) win.create_whole_view();
    }

    @TargetApi(24)
    public void set_cursor( int id, int width, int height, int hotspotx, int hotspoty, int bits[] )
    {
        Log.i( LOGTAG, String.format( "set_cursor id %d size %dx%d hotspot %dx%d", id, width, height, hotspotx, hotspoty ));
        if (bits != null)
        {
            Bitmap bitmap = Bitmap.createBitmap( bits, width, height, Bitmap.Config.ARGB_8888 );
            current_cursor = PointerIcon.create( bitmap, hotspotx, hotspoty );
        }
        else current_cursor = PointerIcon.getSystemIcon( this, id );
        pointer_changed( current_cursor );
        screen_keyboard.cursor_changed( id );
    }

    public void window_pos_changed( int hwnd, int flags, int insert_after, int owner, int style,
                                    Rect window_rect, Rect client_rect, Rect visible_rect )
    {
        WineWindow win = get_window( hwnd );
        if (win != null)
            win.pos_changed( flags, insert_after, owner, style, window_rect, client_rect, visible_rect );
    }

    /* Always post to the UI thread handler instead of using runOnUiThread().
     * runOnUiThread() may execute the runnable immediately if already on the
     * UI thread, which can break assumptions about ordering and lead to crashes.
     * We need deferred execution to preserve the original asynchronous behavior.
     */
    private void postToUiThread(Runnable r) {
        uiHandler.post(r);
    }

    public void createDesktopView()
    {
        postToUiThread( new Runnable() { public void run() { create_desktop_view(); }} );
    }

    public void createWindow( final int hwnd, final boolean is_desktop, final int parent )
    {
        postToUiThread( new Runnable() { public void run() { create_window( hwnd, is_desktop, parent ); }} );
    }

    public void createClientView( final int hwnd )
    {
        postToUiThread( new Runnable() { public void run() { create_client_view( hwnd ); }} );
    }

    public void clientWindowDrawn( final int hwnd )
    {
        postToUiThread( new Runnable() { public void run() {
            WineWindow win = get_window( hwnd );
            if (win != null) win.picture_drawn();
        }} );
    }

    public void destroyWindow( final int hwnd )
    {
        postToUiThread( new Runnable() { public void run() { destroy_window( hwnd ); }} );
    }

    public void setParent( final int hwnd, final int parent )
    {
        postToUiThread( new Runnable() { public void run() { set_window_parent( hwnd, parent ); }} );
    }

    public void setCursor( final int id, final int width, final int height,
                           final int hotspotx, final int hotspoty, final int bits[] )
    {
        if (Build.VERSION.SDK_INT < 24) return;
        postToUiThread( new Runnable() { public void run() { set_cursor( id, width, height, hotspotx, hotspoty, bits ); }} );
    }

    public void windowPosChanged( final int hwnd, final int flags, final int insert_after,
                                  final int owner, final int style,
                                  final int window_left, final int window_top,
                                  final int window_right, final int window_bottom,
                                  final int client_left, final int client_top,
                                  final int client_right, final int client_bottom,
                                  final int visible_left, final int visible_top,
                                  final int visible_right, final int visible_bottom )
    {
        final Rect window_rect = new Rect( window_left, window_top, window_right, window_bottom );
        final Rect client_rect = new Rect( client_left, client_top, client_right, client_bottom );
        final Rect visible_rect = new Rect( visible_left, visible_top, visible_right, visible_bottom );
        postToUiThread( new Runnable() {
            public void run() { window_pos_changed( hwnd, flags, insert_after, owner, style,
                                                    window_rect, client_rect, visible_rect ); }} );
    }
}

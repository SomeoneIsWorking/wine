/*
 * WineActivity class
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

import android.app.Activity;
import android.app.ProgressDialog;
import android.graphics.Rect;
import android.os.Bundle;
import android.util.Log;
import android.view.Display;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

/* Wine on a screen of its own */
public class WineActivity extends Activity
{
    protected WineDesktop desktop;
    private ProgressDialog progress_dialog;

    /* what an app that hosts Wine as part of itself decides */
    protected WineDesktop create_desktop() { return new Desktop(); }

    protected class Desktop extends WineDesktop
    {
        public Desktop() { super( WineActivity.this ); }

        @Override
        protected void show_view( View view ) { setContentView( view ); }

        @Override
        protected Rect window_bounds() { return getWindowManager().getCurrentWindowMetrics().getBounds(); }

        @Override
        protected String desktop_size( Rect window )
        {
            String size = getIntent().getStringExtra( "desktop_size" );
            return size != null ? size : super.desktop_size( window );
        }

        @Override
        protected int desktop_dpi() { return getIntent().hasExtra( "desktop_size" ) ? 96 : super.desktop_dpi(); }

        @Override
        protected void show_progress( final int max, final String message )
        {
            runOnUiThread( new Runnable() { public void run() {
                if (progress_dialog != null) progress_dialog.dismiss();
                progress_dialog = new ProgressDialog( WineActivity.this );
                progress_dialog.setProgressStyle( max > 0 ? ProgressDialog.STYLE_HORIZONTAL
                                                  : ProgressDialog.STYLE_SPINNER );
                progress_dialog.setTitle( "Wine" );
                progress_dialog.setMessage( message );
                progress_dialog.setCancelable( false );
                progress_dialog.setMax( max );
                progress_dialog.show();
            }});
        }

        @Override
        protected void progress_made()
        {
            runOnUiThread( new Runnable() { public void run() { progress_dialog.incrementProgressBy( 1 ); }} );
        }

        @Override
        protected void hide_progress() { if (progress_dialog != null) progress_dialog.dismiss(); }
    }

    @Override
    public void onCreate(Bundle savedInstanceState)
    {
        super.onCreate( savedInstanceState );

        requestWindowFeature( android.view.Window.FEATURE_NO_TITLE );
        /* a game played with a controller gives no touch input to hold the screen on */
        getWindow().addFlags( WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON );
        getWindow().setDecorFitsSystemWindows( false );
        getWindow().getAttributes().layoutInDisplayCutoutMode =
            WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        WindowInsetsController insets = getWindow().getDecorView().getWindowInsetsController();
        insets.hide( WindowInsets.Type.systemBars() );
        insets.setSystemBarsBehavior( WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE );
        getWindow().setSoftInputMode( WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING |
                                      WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN );
        request_refresh_rate( getIntent().getIntExtra( "refresh_rate", 0 ) );

        desktop = create_desktop();
        desktop.start();
    }

    /* the system keeps an app at 60 Hz until its window names a faster mode */
    private void request_refresh_rate( int rate )
    {
        if (rate <= 0) return;
        Display.Mode current = getDisplay().getMode();
        for (Display.Mode mode : getDisplay().getSupportedModes())
        {
            if (mode.getPhysicalWidth() != current.getPhysicalWidth()) continue;
            if (mode.getPhysicalHeight() != current.getPhysicalHeight()) continue;
            if (Math.round( mode.getRefreshRate() ) != rate) continue;
            WindowManager.LayoutParams attributes = getWindow().getAttributes();
            attributes.preferredDisplayModeId = mode.getModeId();
            getWindow().setAttributes( attributes );
            return;
        }
        Log.w( "wine", "the display has no mode of " + rate + " Hz at its size" );
    }

    @Override
    public boolean dispatchKeyEvent( KeyEvent event )
    {
        return desktop.pad_event( event ) || super.dispatchKeyEvent( event );
    }

    @Override
    public boolean dispatchGenericMotionEvent( MotionEvent event )
    {
        return desktop.pad_event( event ) || super.dispatchGenericMotionEvent( event );
    }

    @Override
    public boolean dispatchTouchEvent( MotionEvent event )
    {
        desktop.touched( event );
        return super.dispatchTouchEvent( event );
    }

    @Override
    protected void onPause()
    {
        desktop.release_input();
        super.onPause();
    }

    @Override
    protected void onDestroy()
    {
        desktop.close();
        super.onDestroy();
    }
}

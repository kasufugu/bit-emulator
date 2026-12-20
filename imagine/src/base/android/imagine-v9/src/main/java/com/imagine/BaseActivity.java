/*  This file is part of Imagine.

	Imagine is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Imagine is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with Imagine.  If not, see <http://www.gnu.org/licenses/> */

package com.imagine;

import android.widget.TextView;
import android.widget.PopupWindow;
import android.app.NativeActivity;
import android.app.GameManager;
import android.app.GameState;
import android.content.Intent;
import android.content.Context;
import android.graphics.drawable.Icon;
import android.os.Vibrator;
import android.os.Bundle;
import android.os.Environment;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewConfiguration;
import android.view.Window;
import android.view.WindowManager;
import android.view.Display;
import android.view.InputDevice;
import android.view.Gravity;
import android.view.DisplayCutout;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Matrix;
import android.media.ExifInterface;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.util.DisplayMetrics;
import android.media.AudioManager;
import android.net.Uri;
import android.content.res.AssetManager;
import android.view.inputmethod.InputMethodManager;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothSocket;
import android.content.pm.Signature;
import android.content.pm.PackageManager;
import android.content.pm.ShortcutManager;
import android.content.pm.ShortcutInfo;
import android.content.ContentResolver;
import android.content.SharedPreferences;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.File;
import android.util.Log;
import android.provider.DocumentsContract;
import java.util.Date;
import java.util.ArrayList;
import java.text.DateFormat;

// This class is also named BaseActivity to prevent shortcuts from breaking with previous SDK < 9 APKs

public final class BaseActivity extends NativeActivity implements AudioManager.OnAudioFocusChangeListener
{
	private static final String logTag = "BaseActivity";
	static native void onContentRectChanged(long nativeUserData,
		int left, int top, int right, int bottom, int windowWidth, int windowHeight);
	static native void displayEnumerated(long nativeUserData, Display dpy, int id, float refreshRate,
		long presentationDeadline, int rotation, DisplayMetrics metrics);
	static native void inputDeviceEnumerated(long nativeUserData,
		int devID, InputDevice dev, String name, int src, int kbType,
		int jsAxisBits, int vendorProductId, boolean isPowerButton);
	static native void uriPicked(long nativeUserData, String uri, String name);
	static native void uriPickCancelled(long nativeUserData);
	static native boolean uriFileListed(long nativeUserData, String uri, String name, boolean isDir);
	private static final int commonUILayoutFlags = View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
		| View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
	private Display defaultDpy;
	private long activityResultNativeUserData;
	private static final int REQUEST_OPEN_DOCUMENT_TREE = 1;
	private static final int REQUEST_BT_ON = 2;
	private static final int REQUEST_OPEN_DOCUMENT = 3;

	int deviceFlags()
	{
		// keep in sync with AndroidApplication.hh
		final int permanentMenuKeyBit = 1;
		final int displayCutoutBit = 1 << 1;
		final int handleRotationAnimationBit = 1 << 2;
		final int sustainedPerformanceModeBit = 1 << 3;
		int flags = 0;
		if(android.os.Build.VERSION.SDK_INT >= 14)
		{
			if(ViewConfiguration.get(this).hasPermanentMenuKey())
				flags |= permanentMenuKeyBit;
		}
		if(android.os.Build.VERSION.SDK_INT >= 29)
		{
			DisplayCutout cutout = defaultDpy.getCutout();
			if(cutout != null)
				flags |= displayCutoutBit;
		}
		if(android.os.Build.VERSION.SDK_INT <= 10)
		{
			// Use our on rotation animation on Gingerbread OS versions
			if(!android.os.Build.DISPLAY.contains("cyano")) // CM7 provides its own animation
				flags |= handleRotationAnimationBit;
		}
		if(android.os.Build.VERSION.SDK_INT >= 24)
		{
			PowerManager powerManager = (PowerManager)getSystemService(POWER_SERVICE);
			if(powerManager.isSustainedPerformanceModeSupported())
				flags |= sustainedPerformanceModeBit;
		}
		return flags;
	}

	boolean packageIsInstalled(String name)
	{
		boolean found = false;
		try
		{
			getPackageManager().getPackageInfo(name, 0);
			found = true;
		}
		catch(PackageManager.NameNotFoundException e)
		{
		}
		return found;
	}

	int mainDisplayRotation()
	{
		return defaultDpy.getRotation();
	}

	static long getPresentationDeadlineNanos(Display dpy)
	{
		if(android.os.Build.VERSION.SDK_INT >= 21)
		{
			return dpy.getPresentationDeadlineNanos();
		}
		return 16666666; // assume 16ms
	}

	void enumDisplays(long nativeUserData)
	{
		displayEnumerated(nativeUserData, defaultDpy, Display.DEFAULT_DISPLAY,
			defaultDpy.getRefreshRate(), getPresentationDeadlineNanos(defaultDpy),
			defaultDpy.getRotation(), getResources().getDisplayMetrics());
		if(android.os.Build.VERSION.SDK_INT >= 17)
		{
			DisplayListenerHelper.enumPresentationDisplays(this, nativeUserData);
		}
	}

	void enumInputDevices(long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT >= 12)
		{
			InputDeviceHelper.enumInputDevices(this, nativeUserData);
		}
	}

	String filesDir()
	{
		return getFilesDir().getAbsolutePath();
	}

	// diag41/45: see PickerBreadcrumb
	void pickerBreadcrumb(String stage)
	{
		PickerBreadcrumb.write(this, stage);
	}
	

	// diag44: picker-result recovery. On low-memory devices the
	// process is often killed while the system picker is in the
	// foreground; Android then recreates the activity and delivers
	// onActivityResult with activityResultNativeUserData == 0, and
	// the selection used to be dropped silently. Persist the
	// pending picker (kind + purpose) before launching, and if the
	// result arrives with no native user data, stash it so native
	// code can recover it on startup (takeRecoveredPickerResult).
	private SharedPreferences pickerPrefs()
	{
		return getSharedPreferences("pickerRecovery", Context.MODE_PRIVATE);
	}
	private void setPendingPicker(String kind, String purpose)
	{
		pickerPrefs().edit()
			.putString("pendingKind", kind)
			.putString("pendingPurpose", purpose != null ? purpose : "")
			.commit();
	}
	private void clearPendingPicker()
	{
		pickerPrefs().edit().remove("pendingKind").remove("pendingPurpose").commit();
	}
	private String pendingPickerKind()
	{
		return pickerPrefs().getString("pendingKind", "");
	}
	private void stashRecoveredPickerResult(String uri, String name)
	{
		String purpose = pickerPrefs().getString("pendingPurpose", "");
		pickerPrefs().edit()
			.putString("recoveredPurpose", purpose)
			.putString("recoveredUri", uri)
			.putString("recoveredName", name != null ? name : "")
			.remove("pendingKind").remove("pendingPurpose")
			.commit();
		pickerBreadcrumb("java-result-stashed");
	}
	// returns "purpose\nuri\nname" once, then clears the stash
	String takeRecoveredPickerResult()
	{
		SharedPreferences prefs = pickerPrefs();
		String uri = prefs.getString("recoveredUri", null);
		if(uri == null)
			return null;
		String result = prefs.getString("recoveredPurpose", "") + "\n" + uri
			+ "\n" + prefs.getString("recoveredName", "");
		prefs.edit().remove("recoveredPurpose").remove("recoveredUri")
			.remove("recoveredName").commit();
		return result;
	}

	// diag43: while the system picker is in the foreground, append a
	// heartbeat every 2s so the last line timestamps the process
	// death to within ~2s if it is killed in the background
	private boolean pickerHeartbeatRunning;
	void startPickerHeartbeat()
	{
		if(pickerHeartbeatRunning)
			return;
		pickerHeartbeatRunning = true;
		Thread t = new Thread(new Runnable()
		{
			@Override public void run()
			{
				while(activityResultNativeUserData != 0)
				{
					pickerBreadcrumb("heartbeat");
					try { Thread.sleep(2000); }
					catch(InterruptedException e) { break; }
				}
				pickerHeartbeatRunning = false;
			}
		});
		t.setDaemon(true);
		t.start();
	}

	// diag43: memory-pressure signals around a picker kill
	@Override public void onTrimMemory(int level)
	{
		pickerBreadcrumb("java-trimMemory-" + level);
		super.onTrimMemory(level);
	}

	@Override public void onLowMemory()
	{
		pickerBreadcrumb("java-lowMemory");
		super.onLowMemory();
	}

	String cacheDir()
	{
		return getCacheDir().getAbsolutePath();
	}

	String extMediaDir()
	{
		File[] dirs = getExternalMediaDirs();
		for(File d: dirs)
		{
			if(d != null)
				return d.getAbsolutePath();
		}
		return "";
	}

	static String extStorageDir()
	{
		return Environment.getExternalStorageDirectory().getAbsolutePath();
	}

	static String devName()
	{
		return android.os.Build.DEVICE;
	}
	
	Vibrator systemVibrator()
	{
		Vibrator vibrator = (Vibrator)getSystemService(Context.VIBRATOR_SERVICE);
		boolean hasVibrator = vibrator != null ? true : false;
		if(hasVibrator && android.os.Build.VERSION.SDK_INT >= 11)
		{
			// check if a vibrator is really present
			hasVibrator = vibrator.hasVibrator();
		}
		return hasVibrator ? vibrator : null;
	}
	
	AudioManager audioManager()
	{
		return (AudioManager)getSystemService(Context.AUDIO_SERVICE);
	}
	
	@Override public void onAudioFocusChange(int focusChange)
	{
		//Log.i(logTag, "audio focus change: " focusChange);
	}
	
	void setUIVisibility(int mode)
	{
		if(android.os.Build.VERSION.SDK_INT >= 11)
		{
			int flags = mode | commonUILayoutFlags;
			if((android.os.Build.VERSION.SDK_INT == 16 || android.os.Build.VERSION.SDK_INT == 17)
				&& (mode & View.SYSTEM_UI_FLAG_HIDE_NAVIGATION) == 0)
			{
				// if not hiding navigation, use a "stable" layout so Android 4.1 & 4.2 don't return all 0 view insets
				//Log.i(logTag, "using stable layout");
				flags |= View.SYSTEM_UI_FLAG_LAYOUT_STABLE;
			}
			getWindow().getDecorView().setSystemUiVisibility(flags);
		}
	}

	void setWinFlags(int flags, int mask)
	{
		getWindow().setFlags(flags, mask);
	}

	int winFlags()
	{
		return getWindow().getAttributes().flags;
	}

	Window setMainContentView(long nativeUserData)
	{
		// get rid of NativeActivity's view and layout listener, then add our custom view
		View nativeActivityView = findViewById(android.R.id.content);
		nativeActivityView.getViewTreeObserver().removeGlobalOnLayoutListener(this);
		View contentView;
		if(android.os.Build.VERSION.SDK_INT >= 24)
			contentView = new ContentViewV24(this, nativeUserData);
		else if(android.os.Build.VERSION.SDK_INT >= 16)
			contentView = new ContentViewV16(this, nativeUserData);
		else
			contentView = new ContentViewV9(this, nativeUserData);
		setContentView(contentView);
		contentView.requestFocus();
		return getWindow();
	}

	static void setSystemGestureExclusionRects(Window win, int[] coords)
	{
		if(Build.VERSION.SDK_INT < 29)
			return;
		ArrayList<Rect> rects = new ArrayList<Rect>(coords.length / 4);
		for(int i = 0; i < coords.length; i += 4)
		{
			rects.add(new Rect(coords[i], coords[i+1], coords[i+2], coords[i+3]));
		}
		win.setSystemGestureExclusionRects(rects);
	}

	void addNotification(String onShow, String title, String message)
	{
		NotificationHelper.addNotification(this, onShow, title, message);
	}
	
	void removeNotification()
	{
		NotificationHelper.removeNotification(this);
	}
	
	static native void onBTScanStatus(long nativeBta, int result);
	static native boolean onScanDeviceClass(long nativeBta, int btClass);
	static native void onScanDeviceName(long nativeBta, String name, String addr);
	static native void onBTOn(long nativeBta, boolean success);
	
	BluetoothAdapter btDefaultAdapter(long nativeBta)
	{
		//Log.i(logTag, "btDefaultAdapter()");
		return Bluetooth.defaultAdapter(nativeBta);
	}
	
	int btStartScan(BluetoothAdapter adapter)
	{
		//Log.i(logTag, "btStartScan()");
		return Bluetooth.startScan(this, adapter) ? 1 : 0;
	}
	
	void btCancelScan(BluetoothAdapter adapter)
	{
		Bluetooth.cancelScan(this, adapter);
	}
	
	BluetoothSocket btOpenSocket(BluetoothAdapter adapter, String address, int ch, boolean l2cap)
	{
		//Log.i(logTag, "btOpenSocket()");
		return Bluetooth.openSocket(adapter, address, ch, l2cap);
	}
	
	int btState(BluetoothAdapter adapter)
	{
		return adapter.getState();
	}
	
	void btTurnOn()
	{
		Intent btOn = new Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE);
		startActivityForResult(btOn, REQUEST_BT_ON);
	}
	

	// diag45: lifecycle stages, recorded only while a picker result
	// is pending so normal startup/shutdown does not flood the log.
	// After a kill in the picker these show how far recreation got
	// before onActivityResult (which is delivered after onStart).
	private void pickerLifecycleBreadcrumb(String stage)
	{
		if(!pendingPickerKind().isEmpty())
			pickerBreadcrumb(stage);
	}

	@Override protected void attachBaseContext(Context newBase)
	{
		super.attachBaseContext(newBase);
		pickerBreadcrumb("java-activity-attach");
	}

	@Override protected void onActivityResult(int requestCode, int resultCode, Intent intent)
	{
		// diag45: unconditional entry record (the diag41 record sits
		// inside the RESULT_OK document branch, so a result that
		// arrives in any other shape left no trace at all)
		pickerBreadcrumb("java-onActivityResult-entry req=" + requestCode
			+ " res=" + resultCode
			+ " intent=" + (intent != null ? 1 : 0)
			+ " data=" + (intent != null && intent.getData() != null ? 1 : 0)
			+ " clip=" + (intent != null && intent.getClipData() != null ? 1 : 0)
			+ " userData=" + (activityResultNativeUserData != 0 ? 1 : 0));
		if(requestCode == REQUEST_BT_ON)
		{
			onBTOn(Bluetooth.nativeBta, resultCode == RESULT_OK);
		}
		else if(android.os.Build.VERSION.SDK_INT >= 21 && requestCode == REQUEST_OPEN_DOCUMENT_TREE &&
			resultCode == RESULT_OK && intent != null)
		{
			final ContentResolver resolver = getContentResolver();
			final Uri uri = intent.getData();
			if(uri == null) // diag41: treat as cancel, never dereference
			{
				pickerBreadcrumb("java-uri-null");
				if(activityResultNativeUserData != 0)
					uriPickCancelled(activityResultNativeUserData);
				activityResultNativeUserData = 0;
				clearPendingPicker(); // diag44
				return;
			}
			// Take only the flags actually granted; asking for write
			// when only read was granted throws SecurityException and
			// would lose the selection entirely.
			final int takeFlags = intent.getFlags() &
				(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
			try
			{
				resolver.takePersistableUriPermission(uri, takeFlags);
			}
			catch(Exception e)
			{
				Log.i(logTag, "takePersistableUriPermission exception:" + e.toString());
			}
			final Uri dirUri = DocumentsContract.buildDocumentUriUsingTree(uri, DocumentsContract.getTreeDocumentId(uri));
			String displayName = ContentResolverUtils.uriDisplayName(resolver, dirUri);
			if(displayName == null) displayName = ""; // diag43: native side must never get null
			if(activityResultNativeUserData != 0)
			{
				clearPendingPicker(); // diag44
				uriPicked(activityResultNativeUserData, dirUri.toString(), displayName);
			}
			else if(pendingPickerKind().equals("tree")) // diag44: process was killed in the picker
				stashRecoveredPickerResult(dirUri.toString(), displayName);
			activityResultNativeUserData = 0;
		}
		else if(android.os.Build.VERSION.SDK_INT >= 19 && requestCode == REQUEST_OPEN_DOCUMENT &&
			resultCode == RESULT_OK && intent != null)
		{
			// handles both ACTION_OPEN_DOCUMENT & ACTION_CREATE_DOCUMENT
			pickerBreadcrumb("java-onActivityResult"); // diag41
			final ContentResolver resolver = getContentResolver();
			final Uri uri = intent.getData();
			if(uri == null) // diag41: treat as cancel, never dereference
			{
				pickerBreadcrumb("java-uri-null");
				if(activityResultNativeUserData != 0)
					uriPickCancelled(activityResultNativeUserData);
				activityResultNativeUserData = 0;
				clearPendingPicker(); // diag44
				return;
			}
			// Take only the flags actually granted; asking for write
			// when only read was granted throws SecurityException and
			// would lose the selection entirely.
			final int takeFlags = intent.getFlags() &
				(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
			try
			{
				resolver.takePersistableUriPermission(uri, takeFlags);
			}
			catch(Exception e)
			{
				Log.i(logTag, "takePersistableUriPermission exception:" + e.toString());
			}
			pickerBreadcrumb("java-takePersistable-done"); // diag41
			String displayName = ContentResolverUtils.uriDisplayName(resolver, uri);
			if(displayName == null) displayName = ""; // diag43
			pickerBreadcrumb("java-displayName-done"); // diag41
			if(activityResultNativeUserData != 0)
			{
				clearPendingPicker(); // diag44
				uriPicked(activityResultNativeUserData, uri.toString(), displayName);
			}
			else if(pendingPickerKind().equals("document")) // diag44: process was killed in the picker
				stashRecoveredPickerResult(uri.toString(), displayName);
			activityResultNativeUserData = 0;
		}
		else if(requestCode == REQUEST_OPEN_DOCUMENT_TREE || requestCode == REQUEST_OPEN_DOCUMENT)
		{
			// Picker was cancelled (or returned no data): notify native
			// code so pending folder-selection state is cleared. Without
			// this, native code cannot tell a cancel from a selection
			// that has not been delivered yet.
			pickerBreadcrumb("java-picker-cancelled"); // diag43: terminal stage
			if(activityResultNativeUserData != 0)
				uriPickCancelled(activityResultNativeUserData);
			activityResultNativeUserData = 0;
			clearPendingPicker(); // diag44
		}
	}
	
	@Override public void onGlobalLayout()
	{
		// override to make sure NativeActivity's implementation is never called
		// since our content is laid out with BaseContentView
	}
	
	String intentDataPath()
	{
		//Log.i(logTag, "intent action: " + getIntent().getAction());
		String path = null;
		final Uri uri = getIntent().getData();
		if(uri != null)
		{
			final String scheme = uri.getScheme();
			if(scheme != null && scheme.equals("file"))
			{
				path = uri.getPath();
			}
			else
			{
				path = uri.toString();
			}
			//Log.i(logTag, "path: " + path);
			getIntent().setData(null); // data is one-time use
		}
		return path;
	}
	
	void addViewShortcut(String name, String path)
	{
		Intent viewIntent = new Intent(this, BaseActivity.class);
		viewIntent.setAction(Intent.ACTION_VIEW);
		if(path.charAt(0) == '/')
			viewIntent.setData(Uri.parse("file://" + path));
		else
			viewIntent.setData(Uri.parse(path));
		int icon = getResources().getIdentifier("icon", "mipmap", getPackageName());
		if(Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
		{
			ShortcutManager shortcutManager = getSystemService(ShortcutManager.class);
			ShortcutInfo shortcutInfo = new ShortcutInfo.Builder(this, name)
				.setShortLabel(name)
				.setIcon(Icon.createWithResource(this, icon))
				.setIntent(viewIntent)
				.build();
			shortcutManager.requestPinShortcut(shortcutInfo, null);
		}
		else
		{
			Intent launcherIntent = new Intent();
			launcherIntent.putExtra(Intent.EXTRA_SHORTCUT_INTENT, viewIntent);
			launcherIntent.putExtra(Intent.EXTRA_SHORTCUT_NAME, name);
			final String EXTRA_SHORTCUT_DUPLICATE = "duplicate";
			launcherIntent.putExtra(EXTRA_SHORTCUT_DUPLICATE, false);
			launcherIntent.putExtra(Intent.EXTRA_SHORTCUT_ICON_RESOURCE, Intent.ShortcutIconResource.fromContext(this, icon));
			launcherIntent.setAction("com.android.launcher.action.INSTALL_SHORTCUT");
			sendBroadcast(launcherIntent);
		}
	}
	
	@Override protected void onNewIntent(Intent intent)
	{
		pickerBreadcrumb("java-onNewIntent"); // diag45
		setIntent(intent);
	}
	
	@Override protected void onCreate(Bundle savedInstanceState)
	{
		// diag45: super.onCreate loads libmain.so and runs native
		// init (ANativeActivity_onCreate), so bracket it
		pickerBreadcrumb("java-activity-onCreate-entry saved="
			+ (savedInstanceState != null ? 1 : 0));
		// diag43: record uncaught Java exceptions in the breadcrumb
		// log before the process dies (native crashes / LMK kills
		// cannot be caught this way)
		final Thread.UncaughtExceptionHandler prevHandler =
			Thread.getDefaultUncaughtExceptionHandler();
		Thread.setDefaultUncaughtExceptionHandler(
			new Thread.UncaughtExceptionHandler()
		{
			@Override public void uncaughtException(Thread thread, Throwable ex)
			{
			try
			{
				String msg = ex.getClass().getName() + ": " + ex.getMessage();
				msg = msg.replace('\n', ' ');
				if(msg.length() > 200)
					msg = msg.substring(0, 200);
				pickerBreadcrumb("java-uncaught " + msg);
			}
			catch(Exception e) {}
			if(prevHandler != null)
				prevHandler.uncaughtException(thread, ex);
			else
			{
				android.os.Process.killProcess(android.os.Process.myPid());
				System.exit(10);
			}
			}
		});
		defaultDpy = getWindowManager().getDefaultDisplay();
		Window win = getWindow();
		win.addFlags(WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN | WindowManager.LayoutParams.FLAG_LAYOUT_INSET_DECOR);
		super.onCreate(savedInstanceState);
		pickerBreadcrumb("java-activity-onCreate-super-done"); // diag45
		win.setBackgroundDrawable(null);
		win.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_UNSPECIFIED | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_PAN);
		if(android.os.Build.VERSION.SDK_INT >= 11)
		{
			// NativeActivity explicitly sets the window format to RGB_565, this is fine in Android 2.3 since we default to that
			// and call setFormat ourselves, but in >= 3.0 we only use ANativeWindow_setBuffersGeometry so set the format back to
			// the default value to avoid a spurious surface destroy & create the next time the window flags are set since it may
			// cause the screen to flash
			win.setFormat(PixelFormat.UNKNOWN);
		}
		if(android.os.Build.VERSION.SDK_INT >= 35)
		{
			// Disable ARR to restore usage of ANativeWindow_setFrameRate() API
			win.setFrameRatePowerSavingsBalanced(false);
		}
		pickerLifecycleBreadcrumb("java-activity-onCreate-done"); // diag45
	}
	
	@Override protected void onStart()
	{
		pickerLifecycleBreadcrumb("java-activity-onStart-entry"); // diag45
		super.onStart();
		pickerLifecycleBreadcrumb("java-activity-onStart-done"); // diag45
	}

	@Override protected void onResume()
	{
		pickerLifecycleBreadcrumb("java-activity-onResume-entry"); // diag45
		removeNotification();
		super.onResume();
		pickerLifecycleBreadcrumb("java-activity-onResume-done"); // diag45
	}

	@Override protected void onPause()
	{
		pickerLifecycleBreadcrumb("java-activity-onPause"); // diag45
		super.onPause();
	}

	@Override protected void onStop()
	{
		pickerLifecycleBreadcrumb("java-activity-onStop"); // diag45
		super.onStop();
	}
	
	@Override protected void onDestroy()
	{
		pickerLifecycleBreadcrumb("java-activity-onDestroy"); // diag45
		//Log.i(logTag, "onDestroy");
		removeNotification();
		super.onDestroy();
	}

	TextEntry newTextEntry(final String initialText, final String promptText,
		int x, int y, int width, int height, int fontSize, long nativeUserData)
	{
		return new TextEntry(this, initialText, promptText, x, y, width, height, fontSize, nativeUserData);
	}

	FontRenderer newFontRenderer()
	{
		return new FontRenderer();
	}

	ChoreographerHelper choreographerHelper(long timerAddr)
	{
		if(android.os.Build.VERSION.SDK_INT < 16)
			return null;
		return new ChoreographerHelper(timerAddr);
	}

	InputDeviceListenerHelper inputDeviceListenerHelper(long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT < 16)
			return null;
		return new InputDeviceListenerHelper(this, nativeUserData);
	}
	
	DisplayListenerHelper displayListenerHelper(long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT < 17)
			return null;
		return new DisplayListenerHelper(this, nativeUserData);
	}
	
	MOGAHelper mogaHelper(long nativeUserData)
	{
		return new MOGAHelper(this, nativeUserData);
	}
	
	PresentationHelper presentation(Display display, long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT < 17)
			return null;
		return new PresentationHelper(this, display, nativeUserData);
	}

	StorageManagerHelper storageManagerHelper()
	{
		if(android.os.Build.VERSION.SDK_INT < 24)
			return null;
		return new StorageManagerHelper();
	}

	void setSustainedPerformanceMode(boolean on)
	{
		if(Build.VERSION.SDK_INT >= Build.VERSION_CODES.N)
		{
			getWindow().setSustainedPerformanceMode(on);
		}
	}
	
	Bitmap makeBitmap(int width, int height, int format)
	{
		Bitmap.Config config = Bitmap.Config.ARGB_8888;
		if(format == 4)
			config = Bitmap.Config.RGB_565;
		return Bitmap.createBitmap(width, height, config);
	}
	
	boolean writePNG(Bitmap bitmap, String path)
	{
		boolean success;
		if(Build.VERSION.SDK_INT >= 12)
		{
			bitmap.setHasAlpha(false);
		}
		try
		{
			if(android.os.Build.VERSION.SDK_INT >= 21 && path.charAt(0) != '/')
			{
				int fd = ContentResolverUtils.openUriFd(getContentResolver(), path,
					ContentResolverUtils.WRITE_BIT | ContentResolverUtils.CREATE_BIT);
				ParcelFileDescriptor pfd = ParcelFileDescriptor.adoptFd(fd);
				ParcelFileDescriptor.AutoCloseOutputStream output = new ParcelFileDescriptor.AutoCloseOutputStream(pfd);
				success = bitmap.compress(Bitmap.CompressFormat.PNG, 100, output);
				output.close();
			}
			else
			{
				FileOutputStream output = new FileOutputStream(path);
				success = bitmap.compress(Bitmap.CompressFormat.PNG, 100, output);
				output.close();
			}
		}
		catch(Exception e)
		{
			success = false;
		}
		bitmap.recycle();
		return success;
	}
	
	Bitmap bitmapDecodeAsset(String name)
	{
		AssetManager assets = getAssets();
		InputStream in;
		try
		{
			in = assets.open(name);
		}
		catch(Exception e)
		{
			return null;
		}
		Bitmap bitmap = BitmapFactory.decodeStream(in);
		return bitmap;
	}

	// Decode an image picked through the Storage Access Framework.
	// Going through ContentResolver.openInputStream() is the most
	// tolerant route: it works for providers that only serve a
	// stream (cloud/photo providers, pipes with no seekable fd or
	// reported size), and BitmapFactory handles PNG/JPEG/WebP/GIF
	// (first frame)/HEIF/AVIF as far as the device codecs allow.
	// The result is down-sampled so the longer side stays around
	// 512-1024px and forced to a config native code can lock.
	Bitmap bitmapDecodeUri(String uriStr)
	{
		try
		{
			final Uri uri = Uri.parse(uriStr);
			final ContentResolver resolver = getContentResolver();
			BitmapFactory.Options opts = new BitmapFactory.Options();
			opts.inJustDecodeBounds = true;
			try(InputStream in = resolver.openInputStream(uri))
			{
				if(in == null)
					return null;
				BitmapFactory.decodeStream(in, null, opts);
			}
			if(opts.outWidth <= 0 || opts.outHeight <= 0)
			{
				Log.i(logTag, "bitmapDecodeUri: no bounds for " + uriStr);
				return null;
			}
			int sample = 1;
			while(Math.max(opts.outWidth, opts.outHeight) / (sample * 2) >= 512)
				sample *= 2;
			opts.inJustDecodeBounds = false;
			opts.inSampleSize = sample;
			opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
			Bitmap bitmap;
			try(InputStream in = resolver.openInputStream(uri))
			{
				if(in == null)
					return null;
				bitmap = BitmapFactory.decodeStream(in, null, opts);
			}
			if(bitmap == null)
			{
				Log.i(logTag, "bitmapDecodeUri: decode failed for " + uriStr);
				return null;
			}
			// Wide-gamut/HDR images can come back as RGBA_F16 or
			// HARDWARE bitmaps, which native pixel locking and the
			// pixmap format mapping don't handle; normalize here.
			if(bitmap.getConfig() != Bitmap.Config.ARGB_8888 &&
				bitmap.getConfig() != Bitmap.Config.RGB_565)
			{
				Bitmap converted = bitmap.copy(Bitmap.Config.ARGB_8888, false);
				bitmap.recycle();
				if(converted == null)
					return null;
				bitmap = converted;
			}
			// Apply EXIF orientation (camera photos picked as covers)
			if(Build.VERSION.SDK_INT >= 24)
			{
				int orientation = ExifInterface.ORIENTATION_NORMAL;
				try(InputStream in = resolver.openInputStream(uri))
				{
					if(in != null)
					{
						ExifInterface exif = new ExifInterface(in);
						orientation = exif.getAttributeInt(
							ExifInterface.TAG_ORIENTATION,
							ExifInterface.ORIENTATION_NORMAL);
					}
				}
				catch(Exception ignored) {}
				Matrix matrix = new Matrix();
				switch(orientation)
				{
					case ExifInterface.ORIENTATION_FLIP_HORIZONTAL:
						matrix.postScale(-1, 1); break;
					case ExifInterface.ORIENTATION_ROTATE_180:
						matrix.postRotate(180); break;
					case ExifInterface.ORIENTATION_FLIP_VERTICAL:
						matrix.postScale(1, -1); break;
					case ExifInterface.ORIENTATION_TRANSPOSE:
						matrix.postRotate(90); matrix.postScale(-1, 1); break;
					case ExifInterface.ORIENTATION_ROTATE_90:
						matrix.postRotate(90); break;
					case ExifInterface.ORIENTATION_TRANSVERSE:
						matrix.postRotate(270); matrix.postScale(-1, 1); break;
					case ExifInterface.ORIENTATION_ROTATE_270:
						matrix.postRotate(270); break;
					default:
						break;
				}
				if(!matrix.isIdentity())
				{
					Bitmap rotated = Bitmap.createBitmap(bitmap, 0, 0,
						bitmap.getWidth(), bitmap.getHeight(), matrix, true);
					if(rotated != bitmap)
					{
						bitmap.recycle();
						bitmap = rotated;
					}
				}
			}
			return bitmap;
		}
		catch(Exception e)
		{
			Log.i(logTag, "bitmapDecodeUri exception:" + e.toString());
			return null;
		}
	}
	
	String libDir()
	{
		if(android.os.Build.VERSION.SDK_INT >= 24)
			return null;
		return getApplicationInfo().nativeLibraryDir;
	}
	
	boolean requestPermission(String permission)
	{
		if(android.os.Build.VERSION.SDK_INT < 23)
			return true;
		if(checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED)
			return true;
		requestPermissions(new String[]{permission}, 0);
		return false;
	}

	void makeErrorPopup(String text)
	{
		TextView view = new TextView(this);
		view.setText(text);
		final PopupWindow win = new PopupWindow(view, ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
		final View contentView = findViewById(android.R.id.content);
		contentView.post(new Runnable() {
			public void run() {
				win.showAtLocation(contentView, Gravity.CENTER, 0, 0);
			}
		});
	}

	void openURL(String url)
	{
		Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
		try
		{
			startActivity(intent);
		}
		catch(Exception e)
		{
			//Log.e(logTag, "error starting activity for URL:" + url);
		}
	}

	static String formatDateTime(long time)
	{
		return DateFormat.getDateTimeInstance(DateFormat.SHORT, DateFormat.MEDIUM).format(new Date(time));
	}

	void setGameState(boolean isLoading, int state)
	{
		if(Build.VERSION.SDK_INT < 33)
			return;
		GameManager gameManager = getSystemService(GameManager.class);
		if(gameManager == null)
			return;
		GameState gameState = new GameState(isLoading, state);
		gameManager.setGameState(gameState);
	}

	// Storage Access Framework support

	boolean openDocumentTree(long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT < 21)
			return false;
		activityResultNativeUserData = nativeUserData;
		setPendingPicker("tree", ""); // diag44
		Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
		intent.putExtra(Intent.EXTRA_LOCAL_ONLY, true); // diag44: no cloud providers
		try
		{
			startActivityForResult(intent, REQUEST_OPEN_DOCUMENT_TREE);
			startPickerHeartbeat(); // diag43
		}
		catch(Exception e)
		{
			return false;
		}
		return true;
	}

	boolean openDocument(long nativeUserData, String purpose)
	{
		// diag47: subdivide picker-launch; diag46 log died after
		// picker-launch+heartbeat with no onPause/onStop recorded
		pickerBreadcrumb("java-openDocument-entry");
		if(android.os.Build.VERSION.SDK_INT < 19)
			return false;
		activityResultNativeUserData = nativeUserData;
		setPendingPicker("document", purpose); // diag44
		pickerBreadcrumb("java-openDocument-pending-set");
		Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
		intent.addCategory(Intent.CATEGORY_OPENABLE);
		intent.setType("application/*");
		intent.putExtra(Intent.EXTRA_LOCAL_ONLY, true); // diag44: no cloud providers
		pickerBreadcrumb("java-openDocument-intent-built");
		try
		{
			pickerBreadcrumb("java-startActivityForResult-entry");
			startActivityForResult(intent, REQUEST_OPEN_DOCUMENT);
			pickerBreadcrumb("java-startActivityForResult-done");
			startPickerHeartbeat(); // diag43
			pickerBreadcrumb("java-heartbeat-started");
		}
		catch(Exception e)
		{
			pickerBreadcrumb("java-openDocument-exception " + e.getClass().getName());
			return false;
		}
		return true;
	}

	boolean openImageDocument(long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return false;
		activityResultNativeUserData = nativeUserData;
		setPendingPicker("document", ""); // diag44
		Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
		intent.addCategory(Intent.CATEGORY_OPENABLE);
		intent.setType("image/*");
		intent.putExtra(Intent.EXTRA_LOCAL_ONLY, true); // diag44
		try
		{
			startActivityForResult(intent, REQUEST_OPEN_DOCUMENT);
			startPickerHeartbeat(); // diag43
		}
		catch(Exception e)
		{
			return false;
		}
		return true;
	}

	boolean createDocument(long nativeUserData)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return false;
		activityResultNativeUserData = nativeUserData;
		setPendingPicker("document", ""); // diag44
		Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
		intent.addCategory(Intent.CATEGORY_OPENABLE);
		intent.setType("application/octet-stream");
		try
		{
			startActivityForResult(intent, REQUEST_OPEN_DOCUMENT);
			startPickerHeartbeat(); // diag43
		}
		catch(Exception e)
		{
			return false;
		}
		return true;
	}

	int openUriFd(String uriStr, int flags)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return -1;
		return ContentResolverUtils.openUriFd(getContentResolver(), uriStr, flags);
	}

	boolean uriExists(String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return false;
		return ContentResolverUtils.uriExists(getContentResolver(), uriStr);
	}

	String uriLastModified(String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return null;
		return ContentResolverUtils.uriLastModified(getContentResolver(), uriStr);
	}

	long uriLastModifiedTime(String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return 0;
		return ContentResolverUtils.uriLastModifiedTime(getContentResolver(), uriStr);
	}

	String uriDisplayName(String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return null;
		return ContentResolverUtils.uriDisplayName(getContentResolver(), uriStr);
	}

	int uriFileType(String uriStr)
	{
		// enum values are defined in FSDefs.hh
		if(android.os.Build.VERSION.SDK_INT < 19)
			return 0;
		String t =  ContentResolverUtils.uriMimeType(getContentResolver(), uriStr);
		if(t.isEmpty())
			return -1; // not found
		if(ContentResolverUtils.isDirMimeType(t))
			return 2;
		return 1; // regular file
	}

	boolean deleteUri(String uriStr, boolean isDir)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return false;
		return ContentResolverUtils.deleteUri(getContentResolver(), uriStr, isDir);
	}

	boolean renameUri(String oldUriStr, String newUriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 24)
			return false;
		return ContentResolverUtils.renameUri(getContentResolver(), oldUriStr, newUriStr);
	}

	boolean createDirUri(String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 21)
			return false;
		return ContentResolverUtils.createDirUri(getContentResolver(), uriStr);
	}

	boolean listUriFiles(long nativeUserData, String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 21)
			return false;
		return ContentResolverUtils.listUriFiles(getContentResolver(), nativeUserData, uriStr);
	}

	String createChildDocumentUri(String parentUriStr, String name, boolean isDir)
	{
		if(android.os.Build.VERSION.SDK_INT < 21)
			return null;
		return ContentResolverUtils.createChildDocument(getContentResolver(), parentUriStr, name, isDir);
	}

	boolean writeUriBytes(String uriStr, byte[] data)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return false;
		return ContentResolverUtils.writeUriBytes(getContentResolver(), uriStr, data);
	}

	long uriSize(String uriStr)
	{
		if(android.os.Build.VERSION.SDK_INT < 19)
			return -1;
		return ContentResolverUtils.uriSize(getContentResolver(), uriStr);
	}
}

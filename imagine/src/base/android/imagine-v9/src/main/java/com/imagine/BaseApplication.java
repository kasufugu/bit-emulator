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

import android.app.Application;
import android.content.Context;

// diag45: earliest Java entry points, recorded so a process that is
// killed while the system picker is in the foreground and then
// recreated for the result can be told apart from one the system
// never recreates at all (no java-app-* line after picker-launch).
public final class BaseApplication extends Application
{
	@Override protected void attachBaseContext(Context base)
	{
		super.attachBaseContext(base);
		PickerBreadcrumb.write(this, "java-app-attach");
	}

	@Override public void onCreate()
	{
		PickerBreadcrumb.write(this, "java-app-onCreate-entry");
		super.onCreate();
		PickerBreadcrumb.write(this, "java-app-onCreate-done");
	}
}

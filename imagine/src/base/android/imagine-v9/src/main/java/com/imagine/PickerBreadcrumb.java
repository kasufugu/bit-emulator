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

import android.content.Context;
import java.io.File;
import java.io.FileOutputStream;

// diag41/45: append one flushed+synced line to picker-breadcrumb.log
// (the same file the native side writes) so a process kill around
// the system picker leaves the last reached stage on disk. Static so
// Application/Activity lifecycle entry points can record before any
// native code has run.
final class PickerBreadcrumb
{
	static void write(Context context, String stage)
	{
		try
		{
			File logFile = new File(context.getFilesDir(), "picker-breadcrumb.log");
			// diag43: heartbeat lines would grow the log without
			// bound; keep only the recent tail
			if(logFile.length() > 65536)
			{
				byte[] data = new byte[(int)logFile.length()];
				java.io.FileInputStream in = new java.io.FileInputStream(logFile);
				int read = in.read(data);
				in.close();
				int start = Math.max(0, read - 32768);
				while(start < read && data[start] != '\n')
					start++;
				FileOutputStream trunc = new FileOutputStream(logFile, false);
				if(start + 1 < read)
					trunc.write(data, start + 1, read - start - 1);
				trunc.flush();
				trunc.getFD().sync();
				trunc.close();
			}
			byte[] line = ((System.currentTimeMillis() / 1000) + " " + stage + "\n").getBytes();
			FileOutputStream out = new FileOutputStream(logFile, true);
			out.write(line);
			out.flush();
			out.getFD().sync();
			out.close();
			// diag47: mirror every line to user-readable folders.
			// The diag43 copy only happened at startup when the
			// previous picker segment looked incomplete, so a crash
			// after a terminal stage left a stale copy that ended
			// at picker-launch and hid where the process died.
			try
			{
				for(File dir : context.getExternalMediaDirs())
					appendLine(dir, line);
				appendLine(context.getExternalFilesDir(null), line);
			}
			catch(Exception e) {}
		}
		catch(Exception e)
		{
		}
	}

	private static void appendLine(File dir, byte[] line)
	{
		if(dir == null)
			return;
		try
		{
			dir.mkdirs();
			FileOutputStream out = new FileOutputStream(
				new File(dir, "picker-breadcrumb.log"), true);
			out.write(line);
			out.flush();
			out.getFD().sync();
			out.close();
		}
		catch(Exception e) {}
	}
}

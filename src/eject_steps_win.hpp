#pragma once

#include <Windows.h>
#include <cfgmgr32.h>
#include <initguid.h> // Before ioevent.h, so that its GUIDs are defined: selectany, in every includer
#include <ioevent.h>

#include <stdint.h>

namespace thin_io {

enum class eject_step : uint8_t {
	none,
	started,      // Every handle on the volume must close before the callback returns
	ended,        // The volume stayed, or its media is gone: the next access tells which
	deviceRemoved
};

// Safely Remove of removable media locks the volume, sends no query-remove, and unlocks it once the media is ejected.
// An unlock ends the eject without telling whether it completed: a program that locks and unlocks the volume without an eject
// looks the same, and so does an eject blocked on another volume of the disk.
// A dismount alone has no completion event: the volume is mounted again on its next access.
// A device eject (CM_Request_Device_Eject) sends query-remove, remove-pending and remove-complete, with no lock or unlock.
// Windows waits up to 30 s for each notification callback, then goes on without it (measured with test_removable_win.cpp).
[[nodiscard]] inline eject_step ejectStepOf(const CM_NOTIFY_ACTION action, const PCM_NOTIFY_EVENT_DATA eventData) noexcept
{
	switch (action)
	{
	case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
		return eject_step::started;
	case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
		return eject_step::ended;
	case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
	case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
		return eject_step::deviceRemoved;
	case CM_NOTIFY_ACTION_DEVICECUSTOMEVENT:
	{
		if (eventData == nullptr)
			return eject_step::none;

		const GUID& event = eventData->u.DeviceHandle.EventGuid;
		if (::IsEqualGUID(event, GUID_IO_VOLUME_LOCK) || ::IsEqualGUID(event, GUID_IO_VOLUME_DISMOUNT))
			return eject_step::started;
		if (::IsEqualGUID(event, GUID_IO_VOLUME_LOCK_FAILED) || ::IsEqualGUID(event, GUID_IO_VOLUME_DISMOUNT_FAILED) || ::IsEqualGUID(event, GUID_IO_VOLUME_MOUNT)
			|| ::IsEqualGUID(event, GUID_IO_VOLUME_UNLOCK))
			return eject_step::ended;
		return eject_step::none;
	}
	default:
		return eject_step::none;
	}
}

} // namespace thin_io

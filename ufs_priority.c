// SPDX-License-Identifier: GPL-2.0
#include <linux/tracepoint.h>
#include <scsi/scsi.h>
#include <scsi/scsi_cmnd.h>
#include <trace/hooks/ufshcd.h>
#include <ufs/ufs.h>
#include <ufs/ufshcd.h>

#include "smart_deadline.h"
#include "smart_io_log.h"
#include "ufs_priority.h"

static void smart_io_ufs_send_command(void *unused, struct ufs_hba *hba,
				      struct ufshcd_lrb *lrbp)
{
	struct request *rq;

	if (!lrbp || !lrbp->cmd || !lrbp->ucd_req_ptr)
		return;

	rq = scsi_cmd_to_rq(lrbp->cmd);
	if (!smart_deadline_rq_is_foreground(rq))
		return;

	lrbp->ucd_req_ptr->header.flags |= UPIU_CMD_FLAGS_CP;
}

int smart_io_ufs_priority_init(void)
{
	int ret;

	ret = register_trace_android_vh_ufs_send_command(
		smart_io_ufs_send_command, NULL);
	if (ret)
		return ret;
	smart_io_log_info("UFS command priority hooks registered.\n");

	return 0;
}

void smart_io_ufs_priority_exit(void)
{
	unregister_trace_android_vh_ufs_send_command(
		smart_io_ufs_send_command, NULL);
	tracepoint_synchronize_unregister();
	smart_io_log_info("UFS command priority hooks unregistered.\n");
}

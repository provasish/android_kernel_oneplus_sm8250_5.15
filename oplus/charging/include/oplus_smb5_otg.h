/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_SMB5_OTG_H_
#define _OPLUS_SMB5_OTG_H_

struct smb5_ext_otg_ops {
	int (*enable)(void);
	int (*disable)(void);
	int (*is_enabled)(void);
};

void smb5_register_ext_otg_ops(const struct smb5_ext_otg_ops *ops);
void smb5_unregister_ext_otg_ops(const struct smb5_ext_otg_ops *ops);

#endif /* _OPLUS_SMB5_OTG_H_ */

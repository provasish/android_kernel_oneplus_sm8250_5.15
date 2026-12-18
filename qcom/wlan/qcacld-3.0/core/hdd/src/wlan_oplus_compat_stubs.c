#include <linux/types.h>
#include <linux/compiler.h>

struct hdd_adapter;
struct hdd_context;
struct hdd_priv_data;

bool check_private_miracast_cmd(uint8_t *sub_command, int *sta_quota);
int handle_private_miracast_cmd(struct hdd_adapter *adapter, int sta_quota);
int drv_cmd_smartmcc_get_fw_update_quota(struct hdd_adapter *adapter,
					 struct hdd_context *hdd_ctx,
					 uint8_t *command,
					 uint8_t command_len,
					 struct hdd_priv_data *priv_data);
void wlan_hdd_update_private_mcc_p2p_quota(struct hdd_adapter *adapter,
					   int sta_quota);
unsigned int get_eng_version(void);

bool __weak check_private_miracast_cmd(uint8_t *sub_command, int *sta_quota)
{
	return false;
}

int __weak handle_private_miracast_cmd(struct hdd_adapter *adapter, int sta_quota)
{
	return 0;
}

int __weak drv_cmd_smartmcc_get_fw_update_quota(struct hdd_adapter *adapter,
						struct hdd_context *hdd_ctx,
						uint8_t *command,
						uint8_t command_len,
						struct hdd_priv_data *priv_data)
{
	return 0;
}

void __weak wlan_hdd_update_private_mcc_p2p_quota(struct hdd_adapter *adapter,
						  int sta_quota)
{
}

unsigned int __weak get_eng_version(void)
{
	return 0;
}
